/* RicochetFix - getting each finished game frame onto the screen.
 *
 * Every present starts by copying the game's 800x600 frame into one 32-bit
 * buffer (a single Lock of the virtual surface, or GDI as a fallback). From
 * there it goes to the GPU renderer (gpu.c: Direct3D 11, FSR / bicubic /
 * sharp scaling, Resolution= canvas) or, if that isn't available, to the
 * GDI renderer below. The same buffer feeds the ambient border and repaints.
 */
#include "rf.h"

static IDirectDrawSurface *g_pending;  /* frame waiting to be shown */
static IDirectDrawSurface *g_last;     /* last frame shown */
static DWORD   g_lastPresent;
static int     g_gpuState;             /* 0 = not tried yet, 1 = running, -1 = unavailable */

/* the captured frame: a 32-bit top-down DIB, so GDI can draw it directly */
static HDC     g_frameDC;
static HBITMAP g_frameBmp, g_frameOld;
static DWORD  *g_frame;
static int     g_frameW, g_frameH;
static int     g_haveFrame;

/* timing for the Health log line */
static LONGLONG g_costSum, g_costMax, g_qpf;
static DWORD    g_costN;

int RF_UsingGpu(void)
{
    return g_cfg.renderer != RENDER_GDI && g_gpuState >= 0;
}

static void FreeFrame(void)
{
    if (g_frameDC) {
        if (g_frameOld)
            SelectObject(g_frameDC, g_frameOld);
        DeleteDC(g_frameDC);
    }
    if (g_frameBmp)
        DeleteObject(g_frameBmp);
    g_frameDC = NULL;
    g_frameBmp = g_frameOld = NULL;
    g_frame = NULL;
    g_frameW = g_frameH = 0;
    g_haveFrame = 0;
}

static int EnsureFrame(int w, int h)
{
    BITMAPINFO bi;

    if (g_frameDC && g_frameW == w && g_frameH == h)
        return 1;
    FreeFrame();
    g_frameDC = CreateCompatibleDC(NULL);
    if (!g_frameDC)
        return 0;
    ZeroMemory(&bi, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    g_frameBmp = CreateDIBSection(g_frameDC, &bi, DIB_RGB_COLORS, (void **)&g_frame, NULL, 0);
    if (!g_frameBmp || !g_frame) {
        FreeFrame();
        return 0;
    }
    g_frameOld = (HBITMAP)SelectObject(g_frameDC, g_frameBmp);
    g_frameW = w;
    g_frameH = h;
    return 1;
}

/* Copy the game's frame into g_frame. */
static int Capture(IDirectDrawSurface *src)
{
    HDC sdc;

    if (RF_SurfRead(src, g_frame, g_frameW, g_frameH, g_frameW))
        return 1;
    /* unusual pixel format: let GDI convert it */
    if (RF_SurfGetDC(src, &sdc) != DD_OK)
        return 0;
    BitBlt(g_frameDC, 0, 0, g_frameW, g_frameH, sdc, 0, 0, SRCCOPY);
    RF_SurfReleaseDC(src, sdc);
    GdiFlush();
    return 1;
}

/* ---- GDI renderer (fallback) ------------------------------------------- */

static void PresentGdi(int borderChanged)
{
    const RECT *v = &g_layout.view;          /* canvas == client with GDI */
    int vw = v->right - v->left, vh = v->bottom - v->top;
    HDC wdc = GetDC(g_hwnd);

    if (!wdc)
        return;
    if (vw == g_frameW && vh == g_frameH) {
        BitBlt(wdc, v->left, v->top, vw, vh, g_frameDC, 0, 0, SRCCOPY);
    } else {
        if (g_cfg.scaling == SCALE_SMOOTH || g_cfg.scaling == SCALE_FSR ||
            g_cfg.scaling == SCALE_STRETCH) {
            SetStretchBltMode(wdc, HALFTONE);
            SetBrushOrgEx(wdc, 0, 0, NULL);
        } else {
            SetStretchBltMode(wdc, COLORONCOLOR);
        }
        StretchBlt(wdc, v->left, v->top, vw, vh, g_frameDC, 0, 0, g_frameW, g_frameH, SRCCOPY);
    }
    RF_BorderDrawGdi(wdc, borderChanged);
    ReleaseDC(g_hwnd, wdc);
}

/* ---- showing a frame --------------------------------------------------- */

static void Show(void)
{
    LARGE_INTEGER t0, t1;
    int changed;

    QueryPerformanceCounter(&t0);
    changed = RF_BorderUpdate(g_frame, g_frameW, g_frameH, g_frameW, &g_layout.view,
                              g_layout.canvasW, g_layout.canvasH);
    if (RF_UsingGpu()) {
        if (RF_GpuPresent(g_hwnd, g_frame, g_frameW, g_frameH, g_frameW, &g_layout, g_cfg.vsync)) {
            if (g_gpuState == 0)
                RF_Log("Renderer: GPU - %s, scaling %s", RF_GpuDescription(),
                       RF_ScalingName(g_cfg.scaling));
            g_gpuState = 1;
            goto done;
        }
        /* GPU renderer can't run here: switch to GDI for good */
        RF_Log("Renderer: GDI (the GPU renderer is not available on this system)");
        RF_GpuShutdown();
        g_gpuState = -1;
        RF_RefreshLayout();                  /* Resolution= canvas needs the GPU */
        changed = RF_BorderUpdate(g_frame, g_frameW, g_frameH, g_frameW, &g_layout.view,
                                  g_layout.canvasW, g_layout.canvasH);
    } else if (g_gpuState == 0) {
        RF_Log("Renderer: GDI (Renderer=gdi)");
        g_gpuState = -1;
    }
    PresentGdi(changed);
done:
    QueryPerformanceCounter(&t1);
    t1.QuadPart -= t0.QuadPart;
    g_costSum += t1.QuadPart;
    if (t1.QuadPart > g_costMax)
        g_costMax = t1.QuadPart;
    g_costN++;
}

/* Once a minute: frames shown, present cost, border cost and GDI/USER
 * handle counts. Steady numbers over a long session mean nothing leaks. */
static void LogHealth(void)
{
    static DWORD frames, since;
    DWORD now = GetTickCount();

    frames++;
    if (!since)
        since = now;
    if (now - since >= 60000) {
        HANDLE me = GetCurrentProcess();
        LARGE_INTEGER f;
        double avg, worst;
        unsigned long updates;

        if (!g_qpf) {
            QueryPerformanceFrequency(&f);
            g_qpf = f.QuadPart ? f.QuadPart : 1;
        }
        RF_BorderStats(&avg, &worst, &updates);
        RF_Log("Health: %lu frames/min (%s), present avg %.2f ms max %.2f ms, "
               "border %lu updates avg %.2f ms max %.2f ms, GDI objects %lu, USER objects %lu",
               frames, g_gpuState == 1 ? "GPU" : "GDI",
               g_costN ? (double)g_costSum * 1000.0 / g_qpf / g_costN : 0.0,
               (double)g_costMax * 1000.0 / g_qpf, updates, avg, worst,
               GetGuiResources(me, GR_GDIOBJECTS), GetGuiResources(me, GR_USEROBJECTS));
        frames = 0;
        since = now;
        g_costSum = g_costMax = 0;
        g_costN = 0;
    }
}

void RF_Present(IDirectDrawSurface *src)
{
    if (!g_hwnd || !src || IsIconic(g_hwnd))
        return;
    if (!g_layout.clientW)
        RF_RefreshLayout();
    if (!g_layout.clientW || !EnsureFrame(g_gameW, g_gameH) || !Capture(src))
        return;
    g_haveFrame = 1;
    Show();
    g_last = src;
    g_lastPresent = GetTickCount();
    LogHealth();
}

void RF_Repaint(void)
{
    if (g_haveFrame && g_hwnd && !IsIconic(g_hwnd) && g_layout.clientW)
        Show();
}

void RF_MarkPending(IDirectDrawSurface *src)
{
    g_pending = src;
    /* Safety net in case the engine stops pumping messages for a while. */
    if (GetTickCount() - g_lastPresent > 50)
        RF_FlushPending();
}

void RF_FlushPending(void)
{
    IDirectDrawSurface *s = g_pending;
    if (s) {
        g_pending = NULL;
        RF_Present(s);
    }
}

void RF_ForgetSurface(IDirectDrawSurface *s)
{
    if (g_pending == s) g_pending = NULL;
    if (g_last == s)    g_last = NULL;
}

void RF_WaitVSync(void)
{
    static HRESULT (WINAPI *pDwmFlush)(void);
    static int tried;

    if (!g_cfg.vsync || g_gpuState == 1)     /* the GPU renderer already waits */
        return;
    if (!tried) {
        HMODULE dwm = LoadLibraryA("dwmapi.dll");
        tried = 1;
        if (dwm)
            pDwmFlush = (HRESULT (WINAPI *)(void))GetProcAddress(dwm, "DwmFlush");
    }
    if (pDwmFlush)
        pDwmFlush();
}

void RF_PresentShutdown(void)
{
    RF_GpuShutdown();
    if (g_gpuState == 1)
        g_gpuState = 0;                      /* a new window may use it again */
    g_pending = g_last = NULL;
    FreeFrame();
}

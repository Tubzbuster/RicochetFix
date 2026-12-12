/* RicochetFix - shared declarations. */
#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <ddraw.h>

#define RF_VERSION "0.3.0"

/* ---- config.c ---------------------------------------------------------- */
enum { MODE_OFF, MODE_BORDERLESS, MODE_WINDOWED };
enum { SCALE_SMOOTH, SCALE_SHARP, SCALE_INTEGER, SCALE_STRETCH, SCALE_FSR };
enum { BORDER_BLACK, BORDER_AMBIENT };
enum { RENDER_AUTO, RENDER_GPU, RENDER_GDI };

typedef struct {
    int mode;           /* MODE_* */
    int scaling;        /* SCALE_*: upscaling filter / layout */
    int border;         /* BORDER_*: what fills the bars beside the picture */
    int renderer;       /* RENDER_*: Direct3D 11 or GDI */
    int resW, resH;     /* Resolution= render size, 0 = window/desktop size */
    int sharpness;      /* 0..100, FSR sharpening strength */
    int windowScale;    /* windowed size multiplier, 0 = largest that fits */
    int vsync;          /* wait for the display after each frame */
    int clipCursor;     /* keep the mouse inside the picture (borderless) */
    int altEnter;       /* Alt+Enter toggles borderless <-> windowed */
    int log;
} RFConfig;

extern RFConfig g_cfg;
extern char g_rfDir[MAX_PATH];  /* folder RicochetFix was loaded from, with trailing '\' */
void RF_LoadConfig(void);
void RF_ReadGameResolution(void);
const char *RF_ScalingName(int scaling);

/* ---- log.c ------------------------------------------------------------- */
void RF_LogOpen(void);
void RF_Log(const char *fmt, ...);
void RF_LogClose(void);

/* ---- iat.c ------------------------------------------------------------- */
int RF_PatchIAT(HMODULE mod, const char *dll, const char *func, void *hook, void **orig);
int RF_ModuleImports(HMODULE mod, const char *dll, const char *func);
void RF_PatchPtr(void **slot, void *value);

/* ---- window.c ---------------------------------------------------------- */
/* Where everything goes. The canvas is the image we render: normally the
 * window's client area, or exactly Resolution= when set (GPU renderer). The
 * canvas is then fitted into the client area at canvasRect. */
typedef struct {
    int  clientW, clientH;    /* window client area */
    int  canvasW, canvasH;    /* render size */
    RECT canvasRect;          /* where the canvas is shown, client pixels */
    RECT view;                /* the 4:3 picture inside the canvas, canvas pixels */
    RECT viewClient;          /* the picture in client pixels (mouse mapping) */
} RFLayout;

extern HWND g_hwnd;           /* the game's main window */
extern int  g_gameW, g_gameH; /* the game's internal resolution (800x600) */
extern RFLayout g_layout;
void RF_HookWindowFunctions(HMODULE engine);
void RF_HookAuxModule(HMODULE mod);
void RF_AttachWindow(HWND hwnd);
void RF_SetGameSize(int w, int h);
void RF_RefreshLayout(void);

/* ---- present.c --------------------------------------------------------- */
void RF_Present(IDirectDrawSurface *src);
void RF_Repaint(void);                     /* show the last frame again */
void RF_MarkPending(IDirectDrawSurface *src);
void RF_FlushPending(void);
void RF_ForgetSurface(IDirectDrawSurface *s);
void RF_WaitVSync(void);
int  RF_UsingGpu(void);                    /* GPU renderer active (or about to be) */
void RF_PresentShutdown(void);             /* window destroyed */

/* ---- gpu.c ------------------------------------------------------------- */
/* frame: gameW x gameH, 0x00RRGGBB, pitch in pixels */
int  RF_GpuPresent(HWND hwnd, const DWORD *frame, int fw, int fh, int pitch,
                   const RFLayout *L, int vsync);   /* 0 = failed, fall back to GDI */
void RF_GpuShutdown(void);
const char *RF_GpuDescription(void);

/* ---- border.c ---------------------------------------------------------- */
typedef struct {
    RECT  dst;                /* bar rectangle, canvas pixels */
    RECT  inner;              /* dst minus the dark seam next to the picture */
    const DWORD *pixels;      /* low-res image, w x h, 0x00RRGGBB */
    int   w, h;
    DWORD version;            /* changes whenever the image changes */
} RFBar;

/* Sample the frame (rate-limited) and refresh the bar images.
 * Returns 1 if any bar image or the layout changed. */
int  RF_BorderUpdate(const DWORD *frame, int fw, int fh, int pitch, const RECT *view,
                     int cw, int ch);
int  RF_BorderBars(const RFBar **bars);    /* ambient bars, or 0 when black */
void RF_BorderDrawGdi(HDC wdc, int changed);
void RF_BorderInvalidate(void);
void RF_BorderFree(void);
void RF_BorderStats(double *avgMs, double *maxMs, unsigned long *updates);

/* ---- ddraw_hooks.c ----------------------------------------------------- */
void RF_HookDirectDraw(HMODULE engine);
HRESULT RF_SurfGetDC(IDirectDrawSurface *s, HDC *dc);       /* bypass our hooks */
HRESULT RF_SurfReleaseDC(IDirectDrawSurface *s, HDC dc);
/* Copy a surface into a 0x00RRGGBB buffer; 0 if the format isn't supported. */
int RF_SurfRead(IDirectDrawSurface *s, DWORD *dst, int w, int h, int pitch);

/* fakegame - a stand-in for the Ricochet engines, for testing RicochetFix
 * without the real games (no game code or art involved).
 *
 * It uses DirectDraw the way the Reflexive engines do:
 *   fullscreen  WS_POPUP window, DDSCL_EXCLUSIVE|FULLSCREEN, EnumDisplayModes
 *               (quits if 800x600 isn't listed, like Lost Worlds), then
 *               SetDisplayMode(800, 600, bpp) and a primary flip chain
 *   windowed    DDSCL_NORMAL, primary + clipper + off-screen surface, blitted
 *               to the client rectangle from GetClientRect/ClientToScreen
 *               (Infinity's "Full Screen=0" path)
 * It reads mouse messages straight out of its PeekMessage loop, like the
 * engines, and draws a cursor where it believes the mouse is.
 *
 * Each frame shows a detailed test pattern (small text, 1-pixel lines, fine
 * checkerboards, gradients) for judging upscaling quality.
 *
 *   fakegame.exe [fullscreen16|fullscreen32|windowed] [seconds]
 * Writes fakegame.log (frames, last mouse position) on exit.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <ddraw.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define W 800
#define H 600

static HDC     g_patDC;        /* the static test pattern, drawn once */
static HBITMAP g_patBmp;
static int     g_mouseX = W / 2, g_mouseY = H / 2, g_clicks;
static int     g_quit;

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_DESTROY) {
        g_quit = 1;
        return 0;
    }
    if (m == WM_KEYDOWN && w == VK_ESCAPE) {
        DestroyWindow(h);
        return 0;
    }
    return DefWindowProcA(h, m, w, l);
}

static void Text(HDC dc, int x, int y, int px, const char *face, COLORREF c, const char *s)
{
    HFONT f = CreateFontA(-px, 0, 0, 0, FW_NORMAL, 0, 0, 0, ANSI_CHARSET, 0, 0,
                          ANTIALIASED_QUALITY, 0, face);
    HFONT old = (HFONT)SelectObject(dc, f);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, c);
    TextOutA(dc, x, y, s, (int)strlen(s));
    SelectObject(dc, old);
    DeleteObject(f);
}

static void BuildPattern(void)
{
    BITMAPINFO bi;
    DWORD *px;
    HPEN pen, old;
    int x, y, i;

    ZeroMemory(&bi, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = W;
    bi.bmiHeader.biHeight = -H;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    g_patDC = CreateCompatibleDC(NULL);
    g_patBmp = CreateDIBSection(g_patDC, &bi, DIB_RGB_COLORS, (void **)&px, NULL, 0);
    SelectObject(g_patDC, g_patBmp);

    /* soft colourful background */
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++) {
            double a = sin(x * 0.011) + sin(y * 0.017) + sin((x + y) * 0.007);
            int r = (int)(60 + 40 * sin(a * 2.0)), g = (int)(70 + 40 * sin(a * 2.0 + 2.1)),
                b = (int)(110 + 60 * sin(a * 2.0 + 4.2));
            px[y * W + x] = (DWORD)(r << 16 | g << 8 | b);
        }
    /* fine checkerboards: 1 px and 2 px */
    for (y = 20; y < 120; y++)
        for (x = 20; x < 120; x++)
            px[y * W + x] = ((x ^ y) & 1) ? 0xFFFFFF : 0x000000;
    for (y = 20; y < 120; y++)
        for (x = 130; x < 230; x++)
            px[y * W + x] = (((x >> 1) ^ (y >> 1)) & 1) ? 0xFFFFFF : 0x000000;
    /* grey and colour ramps */
    for (y = 130; y < 160; y++)
        for (x = 20; x < 530; x++) {
            int v = (x - 20) * 255 / 509;
            px[y * W + x] = (DWORD)(v << 16 | v << 8 | v);
            px[(y + 32) * W + x] = (DWORD)(v << 16 | (255 - v) << 8 | ((v * 3) & 255));
        }

    /* 1-pixel line fan and circles */
    pen = CreatePen(PS_SOLID, 1, RGB(255, 255, 255));
    old = (HPEN)SelectObject(g_patDC, pen);
    for (i = 0; i <= 16; i++) {
        MoveToEx(g_patDC, 640, 120, NULL);
        LineTo(g_patDC, 640 + (int)(140 * cos(i * 3.14159 / 32)), 120 - (int)(100 * sin(i * 3.14159 / 32)));
    }
    SelectObject(g_patDC, GetStockObject(NULL_BRUSH));
    for (i = 6; i < 60; i += 6)
        Ellipse(g_patDC, 700 - i, 220 - i, 700 + i, 220 + i);
    SelectObject(g_patDC, old);
    DeleteObject(pen);

    /* bricks with bevels, like a brick breaker */
    for (y = 0; y < 4; y++)
        for (x = 0; x < 9; x++) {
            RECT r = { 30 + x * 82, 220 + y * 30, 30 + x * 82 + 76, 220 + y * 30 + 24 };
            HBRUSH b = CreateSolidBrush(RGB(80 + x * 18, 140 - y * 25, 200 - x * 15));
            FillRect(g_patDC, &r, b);
            DeleteObject(b);
            r.bottom = r.top + 3;
            FillRect(g_patDC, &r, (HBRUSH)GetStockObject(WHITE_BRUSH));
        }

    /* text at many sizes: the best test of upscaling sharpness */
    Text(g_patDC, 30, 350, 32, "Arial", RGB(255, 255, 255), "RicochetFix upscaling test");
    Text(g_patDC, 30, 392, 20, "Arial", RGB(255, 230, 120), "The quick brown fox jumps over the lazy dog 0123456789");
    Text(g_patDC, 30, 420, 14, "Tahoma", RGB(255, 255, 255), "Level 1 of 14   Score 0   Speed 58   Ion Spheres 2   Golden Rings 5/5");
    Text(g_patDC, 30, 440, 11, "Tahoma", RGB(200, 255, 255), "Small 11px text: Version 3 Build 68 - Reflexive style HUD labels and menus");
    Text(g_patDC, 30, 456, 9, "Tahoma", RGB(255, 255, 255), "Tiny 9px text: if you can read this after upscaling, the filter keeps detail.");
    {
        RECT box = { 30, 480, 770, 560 };
        FillRect(g_patDC, &box, (HBRUSH)GetStockObject(WHITE_BRUSH));
        Text(g_patDC, 40, 488, 24, "Times New Roman", RGB(0, 0, 0), "Dark text on light: Play Game  High Scores  Options");
        Text(g_patDC, 40, 522, 12, "Tahoma", RGB(20, 20, 120), "12px dark text: edges should stay crisp without halos or ringing.");
    }
}

static void DrawFrame(HDC dc, int frame)
{
    HBRUSH red = CreateSolidBrush(RGB(255, 60, 40));
    HPEN pen = CreatePen(PS_SOLID, 1, RGB(255, 255, 0)), old;
    int bx = 60 + (int)((W - 120) * (0.5 + 0.5 * sin(frame * 0.05))), by = 580;

    BitBlt(dc, 0, 0, W, H, g_patDC, 0, 0, SRCCOPY);
    SelectObject(dc, red);
    Ellipse(dc, bx - 10, by - 10, bx + 10, by + 10);          /* moving ball */
    old = (HPEN)SelectObject(dc, pen);                          /* the "game cursor" */
    MoveToEx(dc, g_mouseX - 12, g_mouseY, NULL);
    LineTo(dc, g_mouseX + 13, g_mouseY);
    MoveToEx(dc, g_mouseX, g_mouseY - 12, NULL);
    LineTo(dc, g_mouseX, g_mouseY + 13);
    SelectObject(dc, old);
    DeleteObject(pen);
    DeleteObject(red);
}

static HRESULT WINAPI FindMode(LPDDSURFACEDESC d, LPVOID ctx)
{
    if (d->dwWidth == W && d->dwHeight == H)
        *(int *)ctx = 1;
    return DDENUMRET_OK;
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    const char *modeArg = "fullscreen16";
    int seconds = 20, windowed, bpp = 16, frames = 0, found = 0;
    char arg1[32] = "";
    WNDCLASSA wc;
    HWND hwnd;
    LPDIRECTDRAW dd;
    LPDIRECTDRAWSURFACE prim = NULL, back = NULL;
    LPDIRECTDRAWCLIPPER clip = NULL;
    DDSURFACEDESC sd;
    DWORD start;
    MSG msg;
    FILE *log;

    sscanf(cmd, "%31s %d", arg1, &seconds);
    if (arg1[0])
        modeArg = arg1;
    windowed = !strcmp(modeArg, "windowed");
    if (!strcmp(modeArg, "fullscreen32"))
        bpp = 32;

    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = "FakeRicochet";
    RegisterClassA(&wc);
    hwnd = CreateWindowExA(WS_EX_APPWINDOW, "FakeRicochet", "Fake Ricochet (RicochetFix test)",
                           WS_POPUP | WS_VISIBLE | WS_SYSMENU, 0, 0, 0, 0, NULL, NULL, inst, NULL);
    if (windowed) {                    /* the engine restyles for windowed mode */
        RECT r = { 0, 0, W, H };
        SetWindowLongA(hwnd, GWL_STYLE, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE);
        AdjustWindowRectEx(&r, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, FALSE, WS_EX_APPWINDOW);
        SetWindowPos(hwnd, NULL, 100, 100, r.right - r.left, r.bottom - r.top, SWP_FRAMECHANGED);
    }
    BuildPattern();

    if (FAILED(DirectDrawCreate(NULL, &dd, NULL)))
        return 1;
    ZeroMemory(&sd, sizeof(sd));
    sd.dwSize = sizeof(sd);
    if (windowed) {
        IDirectDraw_SetCooperativeLevel(dd, hwnd, DDSCL_NORMAL);
        sd.dwFlags = DDSD_CAPS;
        sd.ddsCaps.dwCaps = DDSCAPS_PRIMARYSURFACE;
        if (FAILED(IDirectDraw_CreateSurface(dd, &sd, &prim, NULL)))
            return 2;
        IDirectDraw_CreateClipper(dd, 0, &clip, NULL);
        IDirectDrawClipper_SetHWnd(clip, 0, hwnd);
        IDirectDrawSurface_SetClipper(prim, clip);
        sd.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT;
        sd.ddsCaps.dwCaps = DDSCAPS_OFFSCREENPLAIN;
        sd.dwWidth = W;
        sd.dwHeight = H;
        if (FAILED(IDirectDraw_CreateSurface(dd, &sd, &back, NULL)))
            return 3;
    } else {
        IDirectDraw_SetCooperativeLevel(dd, hwnd, DDSCL_EXCLUSIVE | DDSCL_FULLSCREEN | DDSCL_ALLOWMODEX);
        IDirectDraw_EnumDisplayModes(dd, 0, NULL, &found, FindMode);
        if (!found) {
            MessageBoxA(hwnd, "Couldn't set resolution", "Fake Ricochet", MB_OK);
            return 4;
        }
        if (FAILED(IDirectDraw_SetDisplayMode(dd, W, H, bpp)))
            return 5;
        sd.dwFlags = DDSD_CAPS | DDSD_BACKBUFFERCOUNT;
        sd.ddsCaps.dwCaps = DDSCAPS_PRIMARYSURFACE | DDSCAPS_FLIP | DDSCAPS_COMPLEX;
        sd.dwBackBufferCount = 2;
        if (FAILED(IDirectDraw_CreateSurface(dd, &sd, &prim, NULL)))
            return 6;
        sd.ddsCaps.dwCaps = DDSCAPS_BACKBUFFER;
        if (FAILED(IDirectDrawSurface_GetAttachedSurface(prim, &sd.ddsCaps, &back)))
            return 7;
    }

    start = GetTickCount();
    while (!g_quit && GetTickCount() - start < (DWORD)seconds * 1000) {
        HDC dc;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            /* like the engines: read the mouse before dispatching */
            if (msg.message == WM_MOUSEMOVE || msg.message == WM_LBUTTONDOWN) {
                g_mouseX = (short)LOWORD(msg.lParam);
                g_mouseY = (short)HIWORD(msg.lParam);
                if (msg.message == WM_LBUTTONDOWN)
                    g_clicks++;
            }
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (g_quit)
            break;
        if (IDirectDrawSurface_GetDC(back, &dc) == DD_OK) {
            DrawFrame(dc, frames);
            IDirectDrawSurface_ReleaseDC(back, dc);
        }
        if (windowed) {
            RECT r;
            POINT p = { 0, 0 };
            GetClientRect(hwnd, &r);
            ClientToScreen(hwnd, &p);
            OffsetRect(&r, p.x, p.y);
            IDirectDrawSurface_Blt(prim, &r, back, NULL, DDBLT_WAIT, NULL);
        } else {
            IDirectDrawSurface_Flip(prim, NULL, DDFLIP_WAIT);
        }
        frames++;
        Sleep(10);                     /* the engines pace themselves too */
    }

    log = fopen("fakegame.log", "w");
    if (log) {
        fprintf(log, "mode=%s frames=%d mouse=%d,%d clicks=%d\n", modeArg, frames, g_mouseX,
                g_mouseY, g_clicks);
        fclose(log);
    }
    if (back && windowed)
        IDirectDrawSurface_Release(back);
    if (prim)
        IDirectDrawSurface_Release(prim);
    if (clip)
        IDirectDrawClipper_Release(clip);
    IDirectDraw_Release(dd);
    timeEndPeriod(1);                  /* imports winmm like the engines do */
    return 0;
}

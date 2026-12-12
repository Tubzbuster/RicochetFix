/* RicochetFix - what fills the bars around the 4:3 picture.
 *
 * Border=ambient: each bar shows a heavily blurred, dimmed continuation of
 * the picture edge next to it, so the bars pick up the colours on screen
 * without adding any artwork of our own. Border=black: plain black bars.
 *
 * How ambient stays cheap (it runs inside the game's own frame):
 *   1. Sample: the picture edge next to a bar is box-averaged straight out
 *      of the captured frame into a tiny grid, e.g. 4x34 cells for a side
 *      bar. All of the "blur" comes from that grid.
 *   2. Smooth: the grid eases towards each new sample, so flashes in the
 *      game don't flicker the bars.
 *   3. Skip: a bar's image is only re-rendered when a cell changed by a
 *      visible amount. Static scenes (menus, pauses) cost almost nothing.
 *   4. Render: each bar becomes a small image (1/4 resolution, bilinear from
 *      the grid, with the brightness fade). The GPU renderer scales it up
 *      with bilinear filtering; the GDI renderer with StretchDIBits. The
 *      dark seam next to the picture stays crisp at full resolution.
 *   5. Rate: sampling happens at most 30 times a second.
 *
 * All coordinates are canvas pixels (see RFLayout). Every size is defined
 * for a 1080-pixel-high canvas and scaled by (canvas height / 1080), so
 * 1440p and 4K look exactly like 1080p.
 *
 * Memory: one small heap image per bar, reallocated only when the layout
 * changes, freed in RF_BorderFree(). No GDI objects are kept.
 */
#include "rf.h"

#define REF_H        1080   /* sizes below are for a 1080p canvas */
#define STRIP_PX     48     /* picture edge sampled, in canvas px at 1080p */
#define GAP_PX       3      /* dark seam between picture and bar, at 1080p */
#define CELLS_LONG   34     /* grid cells along the bar */
#define CELLS_SHORT  4      /* grid cells across the bar */
#define LOWRES       4      /* bar images are 1/LOWRES of the bar size */
#define NEAR_LEVEL   166    /* 0..256: brightness next to the picture (65%) */
#define FAR_LEVEL    90     /* 0..256: far edge, relative to NEAR_LEVEL (35%) */
#define UPDATE_MS    33     /* sample at most ~30 times a second */
#define EASE         85     /* 0..256: how far each sample moves the grid (~1/3) */
#define VISIBLE      192    /* 8.8 fixed point: change worth redrawing (~0.75 level) */

enum { BAR_LEFT, BAR_RIGHT, BAR_TOP, BAR_BOTTOM, BAR_COUNT };

typedef struct {
    RFBar pub;                /* what the renderers see */
    int   side;               /* BAR_* */
    int   cols, rows;         /* grid size */
    int   valid;              /* grid holds a sample */
    int   changed;            /* grid moved visibly since the last render */
    DWORD *img;               /* pub.w x pub.h image */
    int   grid[CELLS_LONG * CELLS_SHORT * 3];  /* smoothed colours, 8.8 fixed point */
} Bar;

static Bar     g_bars[BAR_COUNT];
static RFBar   g_pub[BAR_COUNT];
static int     g_nbars;
static RECT    g_lastView;
static int     g_lastCW, g_lastCH;
static int     g_dirty = 1;            /* bars must be (re)drawn */
static DWORD   g_lastSample;
static DWORD   g_lastBlack;
static DWORD   g_version;
static int    *g_lut;                  /* lookup tables for Render() */
static int     g_lutSize;

/* cost measurement for the Health log line */
static LONGLONG g_costSum, g_costMax, g_qpf;
static DWORD    g_costN;

/* ---- memory ------------------------------------------------------------ */

static void FreeImages(void)
{
    int i;
    for (i = 0; i < BAR_COUNT; i++) {
        if (g_bars[i].img)
            HeapFree(GetProcessHeap(), 0, g_bars[i].img);
        g_bars[i].img = NULL;
    }
    if (g_lut)
        HeapFree(GetProcessHeap(), 0, g_lut);
    g_lut = NULL;
    g_lutSize = 0;
}

void RF_BorderFree(void)
{
    FreeImages();
    g_nbars = 0;
    g_lastCW = g_lastCH = 0;          /* force a fresh layout next time */
    SetRectEmpty(&g_lastView);
    g_dirty = 1;
}

/* ---- layout ------------------------------------------------------------ */

static int LowSize(int n)
{
    return (n + LOWRES - 1) / LOWRES;
}

static void AddBar(int side, int l, int t, int r, int b, int gap)
{
    int alongX = side == BAR_TOP || side == BAR_BOTTOM;
    Bar *bar;
    if (r - l <= 0 || b - t <= 0)
        return;
    bar = &g_bars[g_nbars++];
    ZeroMemory(bar, sizeof(*bar));     /* images were freed by Layout() */
    bar->side = side;
    bar->cols = alongX ? CELLS_LONG : CELLS_SHORT;
    bar->rows = alongX ? CELLS_SHORT : CELLS_LONG;
    SetRect(&bar->pub.dst, l, t, r, b);
    bar->pub.inner = bar->pub.dst;
    switch (side) {                    /* leave the seam next to the picture dark */
    case BAR_LEFT:   bar->pub.inner.right -= gap;  break;
    case BAR_RIGHT:  bar->pub.inner.left += gap;   break;
    case BAR_TOP:    bar->pub.inner.bottom -= gap; break;
    default:         bar->pub.inner.top += gap;    break;
    }
    bar->pub.w = LowSize(r - l);
    bar->pub.h = LowSize(b - t);
}

/* Recompute the bars when the canvas or picture rectangle changes.
 * Returns 1 if the layout changed. */
static int Layout(int cw, int ch, const RECT *v)
{
    int gap, i, need = 0;

    if (cw == g_lastCW && ch == g_lastCH && EqualRect(v, &g_lastView))
        return 0;
    g_lastCW = cw;
    g_lastCH = ch;
    g_lastView = *v;
    gap = (int)(GAP_PX * (double)ch / REF_H + 0.5);
    if (gap < 1)
        gap = 1;

    FreeImages();
    g_nbars = 0;
    AddBar(BAR_LEFT, 0, 0, v->left, ch, gap);              /* full height */
    AddBar(BAR_RIGHT, v->right, 0, cw, ch, gap);           /* full height */
    AddBar(BAR_TOP, v->left, 0, v->right, v->top, gap);    /* between the sides */
    AddBar(BAR_BOTTOM, v->left, v->bottom, v->right, ch, gap);
    g_dirty = 1;

    if (g_cfg.border == BORDER_AMBIENT) {
        for (i = 0; i < g_nbars; i++) {
            Bar *bar = &g_bars[i];
            int n = 4 * (bar->pub.w + bar->pub.h);
            bar->img = (DWORD *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                          sizeof(DWORD) * (size_t)bar->pub.w * bar->pub.h);
            if (n > need)
                need = n;
            if (!bar->img)
                goto fail;
        }
        if (need) {
            g_lut = (int *)HeapAlloc(GetProcessHeap(), 0, sizeof(int) * (size_t)need);
            if (!g_lut)
                goto fail;
            g_lutSize = need;
        }
    }
    return 1;
fail:
    RF_Log("WARNING: could not allocate the border images - using black bars");
    FreeImages();
    return 1;
}

/* ---- ambient: sample --------------------------------------------------- */

/* Box-average the picture edge next to a bar into its grid. */
static void Sample(Bar *bar, const DWORD *frame, int fw, int fh, int pitch,
                   const RECT *v, int ch)
{
    int vw = v->right - v->left, vh = v->bottom - v->top;
    double s = (double)ch / REF_H;
    int sx, sy, sw, sh, cx, cy, x, y, k;

    /* STRIP_PX canvas pixels at 1080p, expressed in game pixels */
    sw = (int)(STRIP_PX * s * fw / (vw > 0 ? vw : 1) + 0.5);
    sh = (int)(STRIP_PX * s * fh / (vh > 0 ? vh : 1) + 0.5);
    if (sw < bar->cols) sw = bar->cols;
    if (sh < bar->rows) sh = bar->rows;
    if (sw > fw) sw = fw;
    if (sh > fh) sh = fh;

    switch (bar->side) {
    case BAR_LEFT:   sx = 0;       sy = 0;       sh = fh; break;
    case BAR_RIGHT:  sx = fw - sw; sy = 0;       sh = fh; break;
    case BAR_TOP:    sx = 0;       sy = 0;       sw = fw; break;
    default:         sx = 0;       sy = fh - sh; sw = fw; break;
    }

    for (cy = 0; cy < bar->rows; cy++) {
        int y0 = sy + cy * sh / bar->rows, y1 = sy + (cy + 1) * sh / bar->rows;
        for (cx = 0; cx < bar->cols; cx++) {
            int x0 = sx + cx * sw / bar->cols, x1 = sx + (cx + 1) * sw / bar->cols;
            unsigned r = 0, g = 0, b = 0, n = 0;
            int *cell = &bar->grid[(cy * bar->cols + cx) * 3];
            int c[3];

            for (y = y0; y < y1; y++) {
                const DWORD *p = frame + (size_t)y * pitch;
                for (x = x0; x < x1; x++) {
                    r += p[x] >> 16 & 255;
                    g += p[x] >> 8 & 255;
                    b += p[x] & 255;
                }
                n += x1 - x0;
            }
            if (!n)
                continue;
            c[0] = (int)((r << 8) / n);
            c[1] = (int)((g << 8) / n);
            c[2] = (int)((b << 8) / n);
            for (k = 0; k < 3; k++) {
                int d = bar->valid ? ((c[k] - cell[k]) * EASE) >> 8 : c[k] - cell[k];
                cell[k] += d;
                if (d >= VISIBLE || d <= -VISIBLE)
                    bar->changed = 1;
            }
        }
    }
    if (!bar->valid)
        bar->changed = 1;
    bar->valid = 1;
}

/* ---- ambient: render --------------------------------------------------- */

/* Map n output pixels onto m grid cells: first cell, second cell, weight. */
static void Weights(int n, int m, int *i0, int *i1, int *f)
{
    int i;
    for (i = 0; i < n; i++) {
        int u = (int)(((i + 0.5) * m / n - 0.5) * 256);  /* 8.8 position */
        if (u < 0) u = 0;
        if (u > (m - 1) * 256) u = (m - 1) * 256;
        i0[i] = u >> 8;
        i1[i] = i0[i] + 1 < m ? i0[i] + 1 : i0[i];
        f[i] = u & 255;
    }
}

/* Render a bar's grid into its low-res image (bilinear + brightness fade). */
static void Render(Bar *bar)
{
    int lw = bar->pub.w, lh = bar->pub.h;
    int alongX = bar->side == BAR_TOP || bar->side == BAR_BOTTOM;
    int nearHigh = bar->side == BAR_LEFT || bar->side == BAR_TOP;  /* picture at high coords */
    int n = alongX ? lh : lw;                                     /* pixels across */
    int *xi0, *xi1, *xf, *yi0, *yi1, *yf, *ramp;
    int x, y, k;

    if (!g_lut || !bar->img || 3 * (lw + lh) + n > g_lutSize)
        return;
    xi0 = g_lut;     xi1 = xi0 + lw;  xf = xi1 + lw;
    yi0 = xf + lw;   yi1 = yi0 + lh;  yf = yi1 + lh;
    ramp = yf + lh;
    Weights(lw, bar->cols, xi0, xi1, xf);
    Weights(lh, bar->rows, yi0, yi1, yf);

    /* brightness: NEAR_LEVEL next to the picture, fading to
     * NEAR_LEVEL * FAR_LEVEL at the far edge */
    for (k = 0; k < n; k++) {
        int d = nearHigh ? (n - 1 - k) : k;
        int t = n > 1 ? (d * 256) / (n - 1) : 0;
        ramp[k] = (NEAR_LEVEL * (256 - (((256 - FAR_LEVEL) * t) >> 8))) >> 8;
    }

    for (y = 0; y < lh; y++) {
        int row[CELLS_LONG * 3];
        const int *r0 = &bar->grid[yi0[y] * bar->cols * 3];
        const int *r1 = &bar->grid[yi1[y] * bar->cols * 3];
        DWORD *out = bar->img + (size_t)y * lw;
        int fy = yf[y];

        for (k = 0; k < bar->cols * 3; k++)            /* vertical pass on the grid */
            row[k] = r0[k] + (((r1[k] - r0[k]) * fy) >> 8);

        for (x = 0; x < lw; x++) {                     /* horizontal pass per pixel */
            const int *a = &row[xi0[x] * 3], *b = &row[xi1[x] * 3];
            int fx = xf[x];
            int m = alongX ? ramp[y] : ramp[x];
            int rr = ((a[0] + (((b[0] - a[0]) * fx) >> 8)) * m) >> 16;
            int gg = ((a[1] + (((b[1] - a[1]) * fx) >> 8)) * m) >> 16;
            int bb = ((a[2] + (((b[2] - a[2]) * fx) >> 8)) * m) >> 16;
            out[x] = (DWORD)(rr << 16 | gg << 8 | bb);
        }
    }
    bar->pub.pixels = bar->img;
    bar->pub.version = ++g_version;
}

/* ---- per frame --------------------------------------------------------- */

static int Ambient(void)
{
    return g_cfg.border == BORDER_AMBIENT && g_lut;
}

void RF_BorderInvalidate(void)
{
    g_dirty = 1;
}

int RF_BorderUpdate(const DWORD *frame, int fw, int fh, int pitch, const RECT *v,
                    int cw, int ch)
{
    DWORD now = GetTickCount();
    LARGE_INTEGER t0, t1;
    int i, changed, sample;

    changed = Layout(cw, ch, v) | g_dirty;
    g_dirty = 0;                                   /* consumed: reported via "changed" */
    if (!g_nbars || !Ambient())
        return changed;

    sample = now - g_lastSample >= UPDATE_MS;
    if (!sample && !changed)
        return 0;                                  /* nothing to do this frame */

    QueryPerformanceCounter(&t0);
    if (sample) {
        for (i = 0; i < g_nbars; i++)
            Sample(&g_bars[i], frame, fw, fh, pitch, v, ch);
        g_lastSample = now;
    }
    for (i = 0; i < g_nbars; i++) {
        Bar *bar = &g_bars[i];
        if (bar->valid && (changed || bar->changed || !bar->pub.pixels)) {
            Render(bar);
            bar->changed = 0;
            changed = 1;
        }
    }
    QueryPerformanceCounter(&t1);
    t1.QuadPart -= t0.QuadPart;
    g_costSum += t1.QuadPart;
    if (t1.QuadPart > g_costMax)
        g_costMax = t1.QuadPart;
    g_costN++;
    return changed;
}

int RF_BorderBars(const RFBar **bars)
{
    int i, n = 0;
    if (!Ambient())
        return 0;
    for (i = 0; i < g_nbars; i++)
        if (g_bars[i].pub.pixels)
            g_pub[n++] = g_bars[i].pub;
    *bars = g_pub;
    return n;
}

/* GDI renderer: canvas == client, so bar rectangles are client pixels. */
void RF_BorderDrawGdi(HDC wdc, int changed)
{
    HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
    DWORD now = GetTickCount();
    int i;

    if (!Ambient()) {
        /* black bars only need painting when something may have covered
         * them, plus a cheap safety refresh twice a second */
        if (changed || now - g_lastBlack >= 500) {
            for (i = 0; i < g_nbars; i++)
                FillRect(wdc, &g_bars[i].pub.dst, black);
            g_lastBlack = now;
        }
        return;
    }
    if (!changed)
        return;
    SetStretchBltMode(wdc, COLORONCOLOR);
    for (i = 0; i < g_nbars; i++) {
        const RFBar *b = &g_bars[i].pub;
        BITMAPINFO bi;
        RECT seam;

        if (!b->pixels)
            continue;
        ZeroMemory(&bi, sizeof(bi));
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = b->w;
        bi.bmiHeader.biHeight = -b->h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        StretchDIBits(wdc, b->dst.left, b->dst.top, b->dst.right - b->dst.left,
                      b->dst.bottom - b->dst.top, 0, 0, b->w, b->h, b->pixels, &bi,
                      DIB_RGB_COLORS, SRCCOPY);
        /* crisp dark seam between picture and bar */
        SubtractRect(&seam, &b->dst, &b->inner);
        FillRect(wdc, &seam, black);
    }
}

/* For the Health log line: average and worst border update in ms, then reset. */
void RF_BorderStats(double *avgMs, double *maxMs, unsigned long *updates)
{
    LARGE_INTEGER f;
    if (!g_qpf) {
        QueryPerformanceFrequency(&f);
        g_qpf = f.QuadPart ? f.QuadPart : 1;
    }
    *updates = g_costN;
    *avgMs = g_costN ? (double)g_costSum * 1000.0 / g_qpf / g_costN : 0;
    *maxMs = (double)g_costMax * 1000.0 / g_qpf;
    g_costSum = g_costMax = 0;
    g_costN = 0;
}

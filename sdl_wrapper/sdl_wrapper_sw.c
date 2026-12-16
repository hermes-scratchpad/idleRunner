/* Software-Renderer für den SDL-Wrapper - siehe sdl_wrapper_sw.h.
 *
 * Alles hier ist auf Geschwindigkeit getrimmt, nicht auf Genauigkeit:
 *  - Nearest-Neighbor überall (keine Filterung), Texel-Mitte-Abtastung wie SDL.
 *  - Pixel = uint32 0xAARRGGBB, Alpha-Blending über zwei Multiplikationen für alle vier Kanäle (SWAR).
 *  - Jede Zeichenart (Kopie, Tönung, Alpha, Screen) hat eine eigene, per Konstante spezialisierte
 *    Schleife; vollständig deckende Bilder werden ohne Alpha-Test kopiert.
 *  - Skalieren/Drehen mit 16.16-Festkomma, bei Drehung wird je Zeile der sichtbare Bereich vorab bestimmt.
 *  - Der Bildspeicher des Fensters wird (X11/MIT-SHM) direkt als Zeichenfläche benutzt, ohne Kopie.
 * Alle Tricks bleiben in dieser Datei; die Spiel-Logik und der Hardware-Pfad bleiben unberührt. */

#include "sdl_wrapper_sw.h"

#include <SDL.h>
#include <SDL_image.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O3")   /* gilt nur für diese Datei, auch wenn das Makefile ohne -O baut */
#endif

#if defined(__GNUC__)
#define AI static inline __attribute__((always_inline))
#else
#define AI static inline
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ---- X11 (direkt, zur Laufzeit geladen) nur auf Desktop-Unix ---- */
#if defined(__unix__) && !defined(__APPLE__) && !defined(__ANDROID__) && defined(__has_include)
#if __has_include(<X11/Xlib.h>) && __has_include(<X11/extensions/XShm.h>) && __has_include(<dlfcn.h>)
#define SW_HAVE_X11 1
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <X11/extensions/XShm.h>
#include <dlfcn.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#endif
#endif

/* ---------------------------------------------------------------- */
/* Bilder / Ziele                                                    */
/* ---------------------------------------------------------------- */

typedef struct {
    uint32_t *px;          /* NULL = Platz frei */
    int w, h;
    int opaque;            /* alle Pixel haben Alpha 255 (bekannt nur für Bilder, nicht für Ziele) */
    int cpu;               /* mit LoadImage() geladen: GetImagePixels() erlaubt */
    int dirty;             /* Ziel ausstehender Befehle (Thread-Modus) */
    int clipOn, cx0, cy0, cx1, cy1;   /* Clip-Rechteck (SDL: je Ziel getrennt), cx1/cy1 exklusiv */
} Img;

static void Flush(void);

static Img *imgs = NULL;
static int  nImgs = 0, capImgs = 0;
static Img  win;                 /* Fenster-Bildspeicher (Ziel 0) */
static int  curId = 0;
static Img *cur = &win;

static SDL_Window *sdlWin = NULL;
static int         useX11 = 0;

static int SetCur(int id)
{
    if (id == 0) { curId = 0; cur = &win; return 1; }
    if (id < 0 || id > nImgs || !imgs[id - 1].px) return 0;
    curId = id; cur = &imgs[id - 1];
    return 1;
}

static Img *GetImg(int id)
{
    if (id <= 0 || id > nImgs || !imgs[id - 1].px) return NULL;
    return &imgs[id - 1];
}

/* nimmt ein fertiges Pixelfeld (Besitz geht über) auf */
static int StoreImg(uint32_t *px, int w, int h, int opaque, int cpu)
{
    if (!px) return 0;
    int slot = -1;
    for (int i = 0; i < nImgs; i++) if (!imgs[i].px) { slot = i; break; }
    if (slot < 0) {
        if (nImgs >= capImgs) {
            Flush();
            int nc = capImgs ? capImgs * 2 : 16;
            Img *n = (Img *)realloc(imgs, (size_t)nc * sizeof(Img));
            if (!n) { free(px); return 0; }
            imgs = n; capImgs = nc;
            cur = curId ? &imgs[curId - 1] : &win;
        }
        slot = nImgs++;
    }
    Img *im = &imgs[slot];
    memset(im, 0, sizeof *im);
    im->px = px; im->w = w; im->h = h; im->opaque = opaque; im->cpu = cpu;
    return slot + 1;
}

/* ---------------------------------------------------------------- */
/* Pixelformat                                                       */
/* ---------------------------------------------------------------- */

/* 0xRRGGBBAA (Spiel) -> 0xAARRGGBB */
AI uint32_t ColToArgb(uint32_t c)
{
    return (c << 24) | (c >> 8);
}

/* RGBA-Bytes (R,G,B,A im Speicher) -> ARGB, liefert per acc die UND-Verknüpfung aller Alpha-Werte */
static void RgbaBytesToArgb(uint32_t *dst, const unsigned char *src, size_t n, uint32_t *acc)
{
    uint32_t a = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        uint32_t v = ((uint32_t)src[4 * i + 3] << 24) | ((uint32_t)src[4 * i] << 16) |
                     ((uint32_t)src[4 * i + 1] << 8) | (uint32_t)src[4 * i + 2];
        dst[i] = v;
        a &= v;
    }
    if (acc) *acc = a;
}

/* ---------------------------------------------------------------- */
/* Mischen                                                           */
/* ---------------------------------------------------------------- */

AI uint32_t D255(uint32_t x)   /* zwei 16-Bit-Spuren je durch 255 (exakt) */
{
    x += 0x00800080u;
    return ((x + ((x >> 8) & 0x00FF00FFu)) >> 8) & 0x00FF00FFu;
}

/* SDL-BLEND: rgb = s*sa + d*(1-sa), a = sa + da*(1-sa).
 * srb/sag sind die bereits mit sa multiplizierten Spuren der Quelle (Alpha-Spur dort mit 255). */
AI uint32_t Blend2(uint32_t srb, uint32_t sag, uint32_t d, uint32_t ia)
{
    uint32_t rb = srb + (d & 0x00FF00FFu) * ia;
    uint32_t ag = sag + ((d >> 8) & 0x00FF00FFu) * ia;
    return D255(rb) | (D255(ag) << 8);
}

AI uint32_t Blend(uint32_t d, uint32_t s, uint32_t sa)
{
    return Blend2((s & 0x00FF00FFu) * sa, (((s >> 8) & 0x00FF00FFu) | 0x00FF0000u) * sa, d, 255u - sa);
}

typedef struct {
    uint32_t mr, mg, mb;   /* Farb-Multiplikatoren (Wert+1, >>8) */
    uint32_t ca;           /* Alpha 0..255 */
} Tint;

enum { M_TC = 1, M_TA = 2, M_OP = 4, M_SC = 8 };

AI uint32_t TintRgb(uint32_t s, const Tint *t)
{
    uint32_t r = (((s >> 16) & 255u) * t->mr) >> 8;
    uint32_t g = (((s >> 8) & 255u) * t->mg) >> 8;
    uint32_t b = ((s & 255u) * t->mb) >> 8;
    return (s & 0xFF000000u) | (r << 16) | (g << 8) | b;
}

AI void Px(const int M, uint32_t *d, uint32_t s, const Tint *t)
{
    if (M & M_SC) {
        if (!(s & 0x00FFFFFFu)) return;
        uint32_t r = (((s >> 16) & 255u) * t->mr) >> 8;
        uint32_t g = (((s >> 8) & 255u) * t->mg) >> 8;
        uint32_t b = ((s & 255u) * t->mb) >> 8;
        uint32_t o = *d;
        uint32_t dr = (o >> 16) & 255u, dg = (o >> 8) & 255u, db = o & 255u;
        uint32_t xr = dr * (255u - r) + 128u, xg = dg * (255u - g) + 128u, xb = db * (255u - b) + 128u;
        r += (xr + (xr >> 8)) >> 8; g += (xg + (xg >> 8)) >> 8; b += (xb + (xb >> 8)) >> 8;
        *d = (o & 0xFF000000u) | (r << 16) | (g << 8) | b;
        return;
    }
    uint32_t sa;
    if (M & M_TA) sa = (M & M_OP) ? t->ca : (((s >> 24) * (t->ca + 1u)) >> 8);
    else          sa = (M & M_OP) ? 255u : (s >> 24);
    if (sa == 0) return;
    if (M & M_TC) s = TintRgb(s, t);
    if (sa == 255) *d = s | 0xFF000000u;
    else           *d = Blend(*d, s, sa);
}

/* ---------------------------------------------------------------- */
/* Clip                                                              */
/* ---------------------------------------------------------------- */

static int GetClip(const Img *t, int *x0, int *y0, int *x1, int *y1)
{
    *x0 = 0; *y0 = 0; *x1 = t->w; *y1 = t->h;
    if (t->clipOn) {
        if (t->cx0 > *x0) *x0 = t->cx0;
        if (t->cy0 > *y0) *y0 = t->cy0;
        if (t->cx1 < *x1) *x1 = t->cx1;
        if (t->cy1 < *y1) *y1 = t->cy1;
    }
    return *x1 > *x0 && *y1 > *y0;
}

void SW_SetClipRect(int x, int y, int w, int h)
{
    if (w < 0) w = 0;
    if (h < 0) h = 0;
    cur->clipOn = 1; cur->cx0 = x; cur->cy0 = y;
    cur->cx1 = (int)((int64_t)x + w > INT32_MAX ? INT32_MAX : x + w);
    cur->cy1 = (int)((int64_t)y + h > INT32_MAX ? INT32_MAX : y + h);
}
void SW_ClearClipRect(void) { cur->clipOn = 0; }

/* ---------------------------------------------------------------- */
/* Skalieren (Nearest, 16.16)                                        */
/* ---------------------------------------------------------------- */

typedef struct { int x0, y0, x1, y1; } Clip;

AI void ScaledBlit(const int M, Img *t, const Clip *cl, const Img *s, int sx, int sy, int sw, int sh,
                   int dx, int dy, int dw, int dh, const Tint *ti)
{
    int cx0 = cl->x0, cy0 = cl->y0, cx1 = cl->x1, cy1 = cl->y1;
    int xs = dx > cx0 ? dx : cx0, xe = (int)((int64_t)dx + dw < cx1 ? dx + dw : cx1);
    int ys = dy > cy0 ? dy : cy0, ye = (int)((int64_t)dy + dh < cy1 ? dy + dh : cy1);
    if (xs >= xe || ys >= ye) return;
    int n = xe - xs;
    const uint32_t *sbase = s->px + (size_t)sy * s->w + sx;

    if (dw == sw && dh == sh) {                      /* 1:1 */
        for (int y = ys; y < ye; y++) {
            const uint32_t *sr = sbase + (size_t)(y - dy) * s->w + (xs - dx);
            uint32_t *d = t->px + (size_t)y * t->w + xs;
            if ((M & M_OP) && !(M & (M_TA | M_TC | M_SC))) memcpy(d, sr, (size_t)n * 4);
            else for (int i = 0; i < n; i++) Px(M, d + i, sr[i], ti);
        }
        return;
    }

    uint32_t stepU = (uint32_t)(((uint64_t)sw << 16) / (uint32_t)dw);
    uint32_t stepV = (uint32_t)(((uint64_t)sh << 16) / (uint32_t)dh);
    uint32_t u0 = (uint32_t)((((uint64_t)(2 * (int64_t)(xs - dx) + 1)) * (uint64_t)sw << 15) / (uint64_t)dw);
    uint32_t v  = (uint32_t)((((uint64_t)(2 * (int64_t)(ys - dy) + 1)) * (uint64_t)sh << 15) / (uint64_t)dh);
    int lastRow = -1;
    uint32_t *prev = NULL;
    for (int y = ys; y < ye; y++, v += stepV) {
        int iv = (int)(v >> 16);
        if (iv >= sh) iv = sh - 1;
        uint32_t *d = t->px + (size_t)y * t->w + xs;
        if ((M & M_OP) && !(M & (M_TA | M_TC | M_SC)) && iv == lastRow && prev) {
            memcpy(d, prev, (size_t)n * 4);           /* gleiche Quellzeile: vorige Zielzeile kopieren */
            continue;
        }
        const uint32_t *sr = sbase + (size_t)iv * s->w;
        uint32_t u = u0;
        if ((M & M_OP) && !(M & (M_TA | M_TC | M_SC))) {
            for (int i = 0; i < n; i++, u += stepU) d[i] = sr[u >> 16];
        } else {
            for (int i = 0; i < n; i++, u += stepU) Px(M, d + i, sr[u >> 16], ti);
        }
        lastRow = iv; prev = d;
    }
}

/* ---------------------------------------------------------------- */
/* Drehen (Nearest, Rückwärtsabbildung)                              */
/* ---------------------------------------------------------------- */

AI int SpanRange(double p0, double dp, double lim, int *lo, int *hi)
{
    if (fabs(dp) < 1e-9) return p0 >= 0 && p0 < lim;
    double a = (0 - p0) / dp, b = (lim - p0) / dp;
    if (a > b) { double q = a; a = b; b = q; }
    if (b < -2 || a > 1e9) return 0;
    int l = a < 0 ? 0 : (a > 1e9 ? 1000000000 : (int)floor(a) - 1);
    int h = b > 1e9 ? 1000000000 : (int)ceil(b) + 1;
    if (l > *lo) *lo = l;
    if (h < *hi) *hi = h;
    return *lo <= *hi;
}

/* Bild s (ganz) auf Rechteck der Größe dw x dh mit Mittelpunkt (cx,cy), um angle (Bogenmaß, im Uhrzeigersinn) gedreht */
AI void AffineBlit(const int M, Img *t, const Clip *cl, const Img *s, double cx, double cy, double dw, double dh,
                   double ang, const Tint *ti)
{
    int cx0 = cl->x0, cy0 = cl->y0, cx1 = cl->x1, cy1 = cl->y1;
    double c = cos(ang), sn = sin(ang);
    double kx = s->w / dw, ky = s->h / dh;
    double ex = (fabs(c) * dw + fabs(sn) * dh) * 0.5, ey = (fabs(sn) * dw + fabs(c) * dh) * 0.5;
    double fx0 = floor(cx - ex), fx1 = ceil(cx + ex), fy0 = floor(cy - ey), fy1 = ceil(cy + ey);
    int bx0 = fx0 < cx0 ? cx0 : (int)fx0, bx1 = fx1 > cx1 ? cx1 : (int)fx1;
    int by0 = fy0 < cy0 ? cy0 : (int)fy0, by1 = fy1 > cy1 ? cy1 : (int)fy1;
    if (bx0 >= bx1 || by0 >= by1) return;

    double dudx = c * kx, dvdx = -sn * ky;
    int32_t dui = (int32_t)lrint(dudx * 65536.0), dvi = (int32_t)lrint(dvdx * 65536.0);
    double hw = dw * 0.5, hh = dh * 0.5;
    uint32_t sw = (uint32_t)s->w, sh = (uint32_t)s->h;
    int n = bx1 - bx0;
    for (int y = by0; y < by1; y++) {
        double rx = bx0 + 0.5 - cx, ry = y + 0.5 - cy;
        double u0 = (rx * c + ry * sn + hw) * kx;
        double v0 = (-rx * sn + ry * c + hh) * ky;
        int lo = 0, hi = n - 1;
        if (!SpanRange(u0, dudx, (double)s->w, &lo, &hi)) continue;
        if (!SpanRange(v0, dvdx, (double)s->h, &lo, &hi)) continue;
        if (lo < 0) lo = 0;
        if (hi > n - 1) hi = n - 1;
        if (lo > hi) continue;
        int32_t u = (int32_t)((u0 + lo * dudx) * 65536.0);
        int32_t v = (int32_t)((v0 + lo * dvdx) * 65536.0);
        uint32_t *d = t->px + (size_t)y * t->w + bx0 + lo;
        for (int i = lo; i <= hi; i++, d++, u += dui, v += dvi) {
            uint32_t iu = (uint32_t)(u >> 16), iv = (uint32_t)(v >> 16);
            if (iu < sw && iv < sh) Px(M, d, s->px[(size_t)iv * sw + iu], ti);
        }
    }
}

/* ---- Spezialisierung nach Modus ---- */

#define M_CASES(FN, ...)                                                                   \
    switch (M) {                                                                           \
    case 0: FN(0, __VA_ARGS__); break;   case 1: FN(1, __VA_ARGS__); break;               \
    case 2: FN(2, __VA_ARGS__); break;   case 3: FN(3, __VA_ARGS__); break;               \
    case 4: FN(4, __VA_ARGS__); break;   case 5: FN(5, __VA_ARGS__); break;               \
    case 6: FN(6, __VA_ARGS__); break;   case 7: FN(7, __VA_ARGS__); break;               \
    default: FN(8, __VA_ARGS__); break;                                                    \
    }

static void ScaledSel(int M, Img *t, const Clip *cl, const Img *s, int sx, int sy, int sw, int sh,
                      int dx, int dy, int dw, int dh, const Tint *ti)
{
    M_CASES(ScaledBlit, t, cl, s, sx, sy, sw, sh, dx, dy, dw, dh, ti)
}

static void AffineSel(int M, Img *t, const Clip *cl, const Img *s, double cx, double cy, double dw, double dh,
                      double ang, const Tint *ti)
{
    M_CASES(AffineBlit, t, cl, s, cx, cy, dw, dh, ang, ti)
}

/* ---------------------------------------------------------------- */
/* Befehle: werden sofort ausgeführt (sw_threads=0) oder gesammelt   */
/* und dann streifenweise von Arbeits-Threads abgearbeitet           */
/* ---------------------------------------------------------------- */

enum { C_SCALED, C_AFFINE, C_FILL, C_LINE, C_PLOT };

typedef struct {
    int type, M;
    Img *t;
    const Img *s;
    Clip cl;                 /* Clip-Rechteck des Ziels zum Zeitpunkt des Aufrufs */
    int ymin, ymax;          /* betroffene Zielzeilen [ymin, ymax) - zum schnellen Verwerfen je Streifen */
    Tint ti;
    union {
        struct { int sx, sy, sw, sh, dx, dy, dw, dh; } sc;
        struct { double cx, cy, dw, dh, ang; } af;
        struct { int x, y, w, h; uint32_t col; } fl;
        struct { int x1, y1, x2, y2; uint32_t col; } ln;
        struct { int x, y; uint32_t col; } pl;
    } u;
} Cmd;

static void ExecFill(Img *t, const Clip *cl, int x, int y, int w, int h, uint32_t col, uint32_t a);
static void ExecLine(Img *t, const Clip *cl, int x1, int y1, int x2, int y2, uint32_t col, uint32_t a);

/* führt einen Befehl aus, beschränkt auf die Zielzeilen [by0, by1) */
static void ExecCmd(const Cmd *c, int by0, int by1)
{
    if (c->ymax <= by0 || c->ymin >= by1) return;
    Clip cl = c->cl;
    if (cl.y0 < by0) cl.y0 = by0;
    if (cl.y1 > by1) cl.y1 = by1;
    if (cl.y1 <= cl.y0) return;
    switch (c->type) {
        case C_SCALED:
            ScaledSel(c->M, c->t, &cl, c->s, c->u.sc.sx, c->u.sc.sy, c->u.sc.sw, c->u.sc.sh,
                      c->u.sc.dx, c->u.sc.dy, c->u.sc.dw, c->u.sc.dh, &c->ti);
            break;
        case C_AFFINE:
            AffineSel(c->M, c->t, &cl, c->s, c->u.af.cx, c->u.af.cy, c->u.af.dw, c->u.af.dh, c->u.af.ang, &c->ti);
            break;
        case C_FILL:
            ExecFill(c->t, &cl, c->u.fl.x, c->u.fl.y, c->u.fl.w, c->u.fl.h, c->u.fl.col, c->ti.ca);
            break;
        case C_LINE:
            ExecLine(c->t, &cl, c->u.ln.x1, c->u.ln.y1, c->u.ln.x2, c->u.ln.y2, c->u.ln.col, c->ti.ca);
            break;
        default: /* C_PLOT */
            if (c->u.pl.x >= cl.x0 && c->u.pl.x < cl.x1 && c->u.pl.y >= cl.y0 && c->u.pl.y < cl.y1)
                c->t->px[(size_t)c->u.pl.y * c->t->w + c->u.pl.x] = c->u.pl.col;
            break;
    }
}

/* ---- Thread-Pool ---- */

#define SW_MAX_PENDING 32768
#define SW_MAX_DIRTY   32

static struct {
    int n;                       /* Arbeits-Threads (0 = aus) */
    SDL_Thread **th;
    SDL_mutex *mx;
    SDL_cond *startC, *doneC;
    unsigned gen;
    int busy, quit;
    Cmd *cmds;                   /* gesammelte Befehle */
    int ncmds, cap;
    int nbands;
    SDL_atomic_t nextBand;
    Img *dirty[SW_MAX_DIRTY];    /* Ziele, in die ausstehende Befehle zeichnen */
    int ndirty;
} P;

static int gThreadsCfg = 0;      /* aus der Konfiguration (SW_SetThreads) */

static void RunBands(void)
{
    for (;;) {
        int b = SDL_AtomicAdd(&P.nextBand, 1);
        if (b >= P.nbands) break;
        for (int i = 0; i < P.ncmds; i++) {
            const Cmd *c = &P.cmds[i];
            int h = c->t->h;
            int by0 = (int)((int64_t)h * b / P.nbands), by1 = (int)((int64_t)h * (b + 1) / P.nbands);
            ExecCmd(c, by0, by1);
        }
    }
}

static int WorkerMain(void *arg)
{
    (void)arg;
    unsigned seen = 0;
    for (;;) {
        SDL_LockMutex(P.mx);
        while (P.gen == seen && !P.quit) SDL_CondWait(P.startC, P.mx);
        if (P.quit) { SDL_UnlockMutex(P.mx); return 0; }
        seen = P.gen;
        SDL_UnlockMutex(P.mx);
        RunBands();
        SDL_LockMutex(P.mx);
        if (--P.busy == 0) SDL_CondSignal(P.doneC);
        SDL_UnlockMutex(P.mx);
    }
}

/* alle gesammelten Befehle fertig zeichnen (Barriere) */
static void Flush(void)
{
    if (P.ncmds == 0) return;
    P.nextBand.value = 0;
    SDL_LockMutex(P.mx);
    P.busy = P.n;
    P.gen++;
    SDL_CondBroadcast(P.startC);
    while (P.busy > 0) SDL_CondWait(P.doneC, P.mx);
    SDL_UnlockMutex(P.mx);
    P.ncmds = 0;
    for (int i = 0; i < P.ndirty; i++) P.dirty[i]->dirty = 0;
    P.ndirty = 0;
}

static void PoolStart(int n)
{
    memset(&P, 0, sizeof P);
    if (n <= 0) return;
    P.mx = SDL_CreateMutex(); P.startC = SDL_CreateCond(); P.doneC = SDL_CreateCond();
    P.th = (SDL_Thread **)calloc((size_t)n, sizeof(SDL_Thread *));
    P.cmds = (Cmd *)malloc(sizeof(Cmd) * 1024);
    if (!P.mx || !P.startC || !P.doneC || !P.th || !P.cmds) { n = 0; }
    P.cap = 1024;
    P.nbands = n * 4 > 64 ? 64 : n * 4;
    int ok = 0;
    for (int i = 0; i < n && P.th; i++) {
        P.th[i] = SDL_CreateThread(WorkerMain, "sw-render", NULL);
        if (P.th[i]) ok++; else break;
    }
    P.n = ok;
    if (ok == 0) {                                  /* Threads nicht möglich: Sofort-Modus */
        if (P.mx) SDL_DestroyMutex(P.mx);
        if (P.startC) SDL_DestroyCond(P.startC);
        if (P.doneC) SDL_DestroyCond(P.doneC);
        free(P.th); free(P.cmds);
        memset(&P, 0, sizeof P);
    }
}

static void PoolStop(void)
{
    if (!P.n) return;
    Flush();
    SDL_LockMutex(P.mx);
    P.quit = 1;
    SDL_CondBroadcast(P.startC);
    SDL_UnlockMutex(P.mx);
    for (int i = 0; i < P.n; i++) SDL_WaitThread(P.th[i], NULL);
    SDL_DestroyMutex(P.mx); SDL_DestroyCond(P.startC); SDL_DestroyCond(P.doneC);
    free(P.th); free(P.cmds);
    memset(&P, 0, sizeof P);
}

/* Befehl abgeben: sofort ausführen oder einreihen */
static void Submit(Cmd *c)
{
    if (!P.n) { ExecCmd(c, INT32_MIN, INT32_MAX); return; }
    /* Lesen aus einem Bild, in das noch gezeichnet wird -> erst fertig zeichnen */
    if (c->s && c->s->dirty) Flush();
    if (P.ncmds >= SW_MAX_PENDING) Flush();
    if (P.ncmds >= P.cap) {
        Cmd *n = (Cmd *)realloc(P.cmds, sizeof(Cmd) * (size_t)P.cap * 2);
        if (!n) { Flush(); ExecCmd(c, INT32_MIN, INT32_MAX); return; }
        P.cmds = n; P.cap *= 2;
    }
    if (!c->t->dirty) {
        if (P.ndirty >= SW_MAX_DIRTY) Flush();
        c->t->dirty = 1;
        P.dirty[P.ndirty++] = c->t;
    }
    P.cmds[P.ncmds++] = *c;
}

static inline void ClampY(Cmd *c, int64_t y0, int64_t y1)
{
    c->ymin = (int)(y0 < INT32_MIN ? INT32_MIN : y0 > INT32_MAX ? INT32_MAX : y0);
    c->ymax = (int)(y1 < INT32_MIN ? INT32_MIN : y1 > INT32_MAX ? INT32_MAX : y1);
}

static int CurClip(Clip *cl) { return GetClip(cur, &cl->x0, &cl->y0, &cl->x1, &cl->y1); }

static void QScaled(int M, const Img *s, int sx, int sy, int sw, int sh, int dx, int dy, int dw, int dh, const Tint *ti)
{
    Cmd c;
    if (!CurClip(&c.cl)) return;
    c.type = C_SCALED; c.M = M; c.t = cur; c.s = s; c.ti = *ti;
    c.u.sc.sx = sx; c.u.sc.sy = sy; c.u.sc.sw = sw; c.u.sc.sh = sh;
    c.u.sc.dx = dx; c.u.sc.dy = dy; c.u.sc.dw = dw; c.u.sc.dh = dh;
    ClampY(&c, dy, (int64_t)dy + dh);
    Submit(&c);
}

static void QAffine(int M, const Img *s, double cx, double cy, double dw, double dh, double ang, const Tint *ti)
{
    Cmd c;
    if (!CurClip(&c.cl)) return;
    c.type = C_AFFINE; c.M = M; c.t = cur; c.s = s; c.ti = *ti;
    c.u.af.cx = cx; c.u.af.cy = cy; c.u.af.dw = dw; c.u.af.dh = dh; c.u.af.ang = ang;
    double ey = (fabs(sin(ang)) * dw + fabs(cos(ang)) * dh) * 0.5;
    ClampY(&c, (int64_t)floor(cy - ey) - 1, (int64_t)ceil(cy + ey) + 1);
    Submit(&c);
}

/* Farbe 0xRRGGBBAA -> Modus + Tönungswerte; 0 = nichts zu zeichnen */
static int PrepTint(const Img *s, int c, Tint *t)
{
    uint32_t u = (uint32_t)c;
    uint32_t r = u >> 24, g = (u >> 16) & 255u, b = (u >> 8) & 255u, a = u & 255u;
    if (a == 0) return -1;
    int M = 0;
    t->mr = r + 1; t->mg = g + 1; t->mb = b + 1; t->ca = a;
    if (r != 255 || g != 255 || b != 255) M |= M_TC;
    if (a != 255) M |= M_TA;
    if (s->opaque) M |= M_OP;
    return M;
}

/* gemeinsamer Einstieg: Quellrechteck -> Zielrechteck (ungedreht) */
static void DrawPart(const Img *s, int sx, int sy, int sw, int sh, int dx, int dy, int dw, int dh, int c)
{
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    if (sx < 0 || sy < 0 || sx + sw > s->w || sy + sh > s->h) {      /* Quelle zuschneiden, Ziel proportional */
        int nx0 = sx < 0 ? 0 : sx, ny0 = sy < 0 ? 0 : sy;
        int nx1 = sx + sw > s->w ? s->w : sx + sw, ny1 = sy + sh > s->h ? s->h : sy + sh;
        if (nx0 >= nx1 || ny0 >= ny1) return;
        double fx = (double)dw / sw, fy = (double)dh / sh;
        int ndx = dx + (int)((nx0 - sx) * fx), ndy = dy + (int)((ny0 - sy) * fy);
        int ndw = (int)((nx1 - nx0) * fx), ndh = (int)((ny1 - ny0) * fy);
        sx = nx0; sy = ny0; sw = nx1 - nx0; sh = ny1 - ny0; dx = ndx; dy = ndy; dw = ndw; dh = ndh;
        if (dw <= 0 || dh <= 0) return;
    }
    Tint ti;
    int M = PrepTint(s, c, &ti);
    if (M < 0) return;
    QScaled(M, s, sx, sy, sw, sh, dx, dy, dw, dh, &ti);
}

void SW_DrawImage(int id, int x, int y, int w, int h)
{
    const Img *s = GetImg(id);
    if (!s) return;
    DrawPart(s, 0, 0, s->w, s->h, x, y, w, h, (int)0xFFFFFFFFu);
}

void SW_DrawImageTint(int id, int x, int y, int w, int h, int c)
{
    const Img *s = GetImg(id);
    if (!s) return;
    DrawPart(s, 0, 0, s->w, s->h, x, y, w, h, c);
}

void SW_DrawImagePartTint(int id, int sx, int sy, int sw, int sh, int dx, int dy, int dw, int dh, int c)
{
    const Img *s = GetImg(id);
    if (!s) return;
    DrawPart(s, sx, sy, sw, sh, dx, dy, dw, dh, c);
}

void SW_DrawImageRotatedTint(int id, int x, int y, double angleDeg, double scale, int c)
{
    const Img *s = GetImg(id);
    if (!s) return;
    double a = fmod(angleDeg, 360.0);
    if (a < 0) a += 360.0;
    int dw = (int)(s->w * scale), dh = (int)(s->h * scale);
    if (dw <= 0 || dh <= 0) return;
    int dx = x - dw / 2, dy = y - dh / 2;
    if (a == 0.0) { DrawPart(s, 0, 0, s->w, s->h, dx, dy, dw, dh, c); return; }
    Tint ti;
    int M = PrepTint(s, c, &ti);
    if (M < 0) return;
    QAffine(M, s, dx + dw / 2.0, dy + dh / 2.0, dw, dh, a * (M_PI / 180.0), &ti);
}

void SW_DrawImageScreen(int id, double cx, double cy, double w, double h, double angleDeg, int c)
{
    const Img *s = GetImg(id);
    if (!s) return;
    uint32_t u = (uint32_t)c, a = u & 255u;
    Tint ti;
    ti.mr = (u >> 24) * a / 255u + 1; ti.mg = ((u >> 16) & 255u) * a / 255u + 1; ti.mb = ((u >> 8) & 255u) * a / 255u + 1;
    ti.ca = 255;
    if (ti.mr == 1 && ti.mg == 1 && ti.mb == 1) return;
    int dx = (int)floor(cx - w / 2), dy = (int)floor(cy - h / 2), dw = (int)ceil(w), dh = (int)ceil(h);
    if (dw <= 0 || dh <= 0) return;
    double ang = fmod(angleDeg, 360.0);
    if (ang == 0.0) { QScaled(M_SC, s, 0, 0, s->w, s->h, dx, dy, dw, dh, &ti); return; }
    QAffine(M_SC, s, dx + dw / 2.0, dy + dh / 2.0, dw, dh, ang * (M_PI / 180.0), &ti);
}

/* ---------------------------------------------------------------- */
/* Rechtecke, Linien, Pixel                                          */
/* ---------------------------------------------------------------- */

static void ExecFill(Img *t, const Clip *cl, int x, int y, int w, int h, uint32_t col, uint32_t a)
{
    int x0 = x > cl->x0 ? x : cl->x0, y0 = y > cl->y0 ? y : cl->y0;
    int x1 = (int64_t)x + w < cl->x1 ? x + w : cl->x1, y1 = (int64_t)y + h < cl->y1 ? y + h : cl->y1;
    if (x0 >= x1 || y0 >= y1) return;
    int n = x1 - x0;
    if (a == 255) {
        col |= 0xFF000000u;
        for (int yy = y0; yy < y1; yy++) {
            uint32_t *d = t->px + (size_t)yy * t->w + x0;
            for (int i = 0; i < n; i++) d[i] = col;
        }
        return;
    }
    uint32_t srb = (col & 0x00FF00FFu) * a, sag = (((col >> 8) & 0x00FF00FFu) | 0x00FF0000u) * a, ia = 255u - a;
    for (int yy = y0; yy < y1; yy++) {
        uint32_t *d = t->px + (size_t)yy * t->w + x0;
        for (int i = 0; i < n; i++) d[i] = Blend2(srb, sag, d[i], ia);
    }
}

void SW_FillRect(int x, int y, int w, int h, int c)
{
    if (w <= 0 || h <= 0) return;
    uint32_t a = (uint32_t)c & 255u;
    if (a == 0) return;
    Cmd cm;
    if (!CurClip(&cm.cl)) return;
    cm.type = C_FILL; cm.t = cur; cm.s = NULL; cm.M = 0; cm.ti.ca = a;
    cm.u.fl.x = x; cm.u.fl.y = y; cm.u.fl.w = w; cm.u.fl.h = h; cm.u.fl.col = ColToArgb((uint32_t)c);
    ClampY(&cm, y, (int64_t)y + h);
    Submit(&cm);
}

static void ExecLine(Img *t, const Clip *cl, int x1, int y1, int x2, int y2, uint32_t col, uint32_t a)
{
    uint32_t srb = (col & 0x00FF00FFu) * a, sag = (((col >> 8) & 0x00FF00FFu) | 0x00FF0000u) * a, ia = 255u - a;
    col |= 0xFF000000u;
    int dx = abs(x2 - x1), dy = -abs(y2 - y1), sx = x1 < x2 ? 1 : -1, sy = y1 < y2 ? 1 : -1;
    int64_t err = (int64_t)dx + dy;
    int x = x1, y = y1;
    for (;;) {
        if (x >= cl->x0 && x < cl->x1 && y >= cl->y0 && y < cl->y1) {
            uint32_t *d = t->px + (size_t)y * t->w + x;
            *d = (a == 255) ? col : Blend2(srb, sag, *d, ia);
        }
        if (x == x2 && y == y2) break;
        int64_t e2 = 2 * err;
        if (e2 >= dy) { err += dy; x += sx; }
        if (e2 <= dx) { err += dx; y += sy; }
    }
}

void SW_DrawLine(int x1, int y1, int x2, int y2, int c)
{
    if (y1 == y2) { int a = x1 < x2 ? x1 : x2, b = x1 < x2 ? x2 : x1; SW_FillRect(a, y1, b - a + 1, 1, c); return; }
    if (x1 == x2) { int a = y1 < y2 ? y1 : y2, b = y1 < y2 ? y2 : y1; SW_FillRect(x1, a, 1, b - a + 1, c); return; }
    uint32_t a = (uint32_t)c & 255u;
    if (a == 0) return;
    Cmd cm;
    if (!CurClip(&cm.cl)) return;
    cm.type = C_LINE; cm.t = cur; cm.s = NULL; cm.M = 0; cm.ti.ca = a;
    cm.u.ln.x1 = x1; cm.u.ln.y1 = y1; cm.u.ln.x2 = x2; cm.u.ln.y2 = y2; cm.u.ln.col = ColToArgb((uint32_t)c);
    ClampY(&cm, y1 < y2 ? y1 : y2, (int64_t)(y1 < y2 ? y2 : y1) + 1);
    Submit(&cm);
}

void SW_Plot(int x, int y, int c)
{
    Cmd cm;
    if (!CurClip(&cm.cl)) return;
    cm.type = C_PLOT; cm.t = cur; cm.s = NULL; cm.M = 0;
    cm.u.pl.x = x; cm.u.pl.y = y; cm.u.pl.col = ColToArgb((uint32_t)c);
    ClampY(&cm, y, (int64_t)y + 1);
    Submit(&cm);
}

int SW_Point(int x, int y)
{
    Flush();
    if (x < 0 || y < 0 || x >= cur->w || y >= cur->h) return 0;
    uint32_t p = cur->px[(size_t)y * cur->w + x];
    return (int)(((p >> 16) & 255u) << 24 | ((p >> 8) & 255u) << 16 | (p & 255u) << 8 | (p >> 24));
}

/* ---------------------------------------------------------------- */
/* Bilder anlegen / laden                                            */
/* ---------------------------------------------------------------- */

static uint32_t *SurfaceToArgb(SDL_Surface *surf, int *opaque)
{
    SDL_Surface *rgba = surf;
    if (surf->format->format != SDL_PIXELFORMAT_RGBA32) {
        rgba = SDL_ConvertSurfaceFormat(surf, SDL_PIXELFORMAT_RGBA32, 0);
        if (!rgba) return NULL;
    }
    int w = rgba->w, h = rgba->h;
    uint32_t *px = (uint32_t *)malloc((size_t)w * h * 4);
    if (px) {
        uint32_t acc = 0xFFFFFFFFu;
        SDL_LockSurface(rgba);
        for (int y = 0; y < h; y++) {
            uint32_t a2;
            RgbaBytesToArgb(px + (size_t)y * w, (const unsigned char *)rgba->pixels + (size_t)y * rgba->pitch, (size_t)w, &a2);
            acc &= a2;
        }
        SDL_UnlockSurface(rgba);
        *opaque = (acc >> 24) == 255u;
    }
    if (rgba != surf) SDL_FreeSurface(rgba);
    return px;
}

int SW_LoadImage(const char *file)
{
    SDL_Surface *l = IMG_Load(file);
    if (!l) return 0;
    int op = 0;
    uint32_t *px = SurfaceToArgb(l, &op);
    int w = l->w, h = l->h;
    SDL_FreeSurface(l);
    return StoreImg(px, w, h, op, 1);
}

/* Riesige Bilder (Karten) werden wie bei der GPU-Textur verkleinert, sonst frisst der RAM-Bedarf alles auf */
#define SW_MAX_PIXELS (4096 * 4096)

int SW_LoadImageGpu(const char *file)
{
    SDL_Surface *l = IMG_Load(file);
    if (!l) return 0;
    SDL_Surface *cur2 = l;
    while ((int64_t)cur2->w * cur2->h > SW_MAX_PIXELS && cur2->w > 1 && cur2->h > 1) {
        SDL_Surface *half = SDL_CreateRGBSurfaceWithFormat(0, cur2->w / 2, cur2->h / 2, 32, SDL_PIXELFORMAT_RGBA32);
        if (!half) break;
        SDL_SetSurfaceBlendMode(cur2, SDL_BLENDMODE_NONE);
        SDL_BlitScaled(cur2, NULL, half, NULL);
        if (cur2 != l) SDL_FreeSurface(cur2);
        cur2 = half;
    }
    int op = 0;
    uint32_t *px = SurfaceToArgb(cur2, &op);
    int w = cur2->w, h = cur2->h;
    if (cur2 != l) SDL_FreeSurface(cur2);
    SDL_FreeSurface(l);
    return StoreImg(px, w, h, op, 0);
}

int SW_CreateImage(int w, int h)
{
    if (w <= 0 || h <= 0) return 0;
    return StoreImg((uint32_t *)calloc((size_t)w * h, 4), w, h, 0, 0);
}

int SW_CreateImageFromPixels(int w, int h, const void *rgba)
{
    if (w <= 0 || h <= 0 || !rgba) return 0;
    uint32_t *px = (uint32_t *)malloc((size_t)w * h * 4);
    if (!px) return 0;
    uint32_t acc;
    RgbaBytesToArgb(px, (const unsigned char *)rgba, (size_t)w * h, &acc);
    return StoreImg(px, w, h, (acc >> 24) == 255u, 0);
}

int SW_CreateStreamingImage(int w, int h) { return SW_CreateImage(w, h); }

void SW_UpdateImagePixels(int id, const void *rgba)
{
    Flush();
    Img *im = GetImg(id);
    if (!im || !rgba) return;
    uint32_t acc;
    RgbaBytesToArgb(im->px, (const unsigned char *)rgba, (size_t)im->w * im->h, &acc);
    im->opaque = (acc >> 24) == 255u;
}

void SW_DestroyImage(int id)
{
    Flush();
    Img *im = GetImg(id);
    if (!im) return;
    free(im->px);
    memset(im, 0, sizeof *im);
    if (curId == id) { curId = 0; cur = &win; }
}

void SW_DrawOutput(int id) { SetCur(id); }

int *SW_GetImagePixels(int id, int *outW, int *outH)
{
    Img *im = GetImg(id);
    if (!im || !im->cpu) return NULL;
    size_t n = (size_t)im->w * im->h;
    int *r = (int *)malloc(n * sizeof(int));
    if (!r) return NULL;
    for (size_t i = 0; i < n; i++) {
        uint32_t p = im->px[i];
        r[i] = (int)(((p >> 16) & 255u) << 24 | ((p >> 8) & 255u) << 16 | (p & 255u) << 8 | (p >> 24));
    }
    if (outW) *outW = im->w;
    if (outH) *outH = im->h;
    return r;
}

unsigned char *SW_GetImageGreenChannel(int id, int *outW, int *outH)
{
    Img *im = GetImg(id);
    if (!im || !im->cpu) return NULL;
    size_t n = (size_t)im->w * im->h;
    unsigned char *r = (unsigned char *)malloc(n);
    if (!r) return NULL;
    for (size_t i = 0; i < n; i++) r[i] = (unsigned char)(im->px[i] >> 8);
    if (outW) *outW = im->w;
    if (outH) *outH = im->h;
    return r;
}

int SW_SaveScreenshot(const char *file)
{
    Flush();
    SDL_Surface *surf = SDL_CreateRGBSurfaceFrom(cur->px, cur->w, cur->h, 32, cur->w * 4,
                                                 0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0xFF000000u);
    if (!surf) return 1;
    int rc = SDL_SaveBMP(surf, file);
    SDL_FreeSurface(surf);
    return rc != 0;
}

/* ---------------------------------------------------------------- */
/* X11 direkt                                                        */
/* ---------------------------------------------------------------- */

#ifdef SW_HAVE_X11

static struct {
    void *lib, *ext;
    Display *(*Open)(const char *);
    int (*Close)(Display *);
    Window (*CreateSimpleWindow)(Display *, Window, int, int, unsigned, unsigned, unsigned, unsigned long, unsigned long);
    int (*StoreName)(Display *, Window, const char *);
    int (*SelectInput)(Display *, Window, long);
    int (*MapWindow)(Display *, Window);
    Atom (*InternAtom)(Display *, const char *, Bool);
    Status (*SetWMProtocols)(Display *, Window, Atom *, int);
    GC (*CreateGC)(Display *, Drawable, unsigned long, XGCValues *);
    int (*FreeGC)(Display *, GC);
    XImage *(*CreateImage)(Display *, Visual *, unsigned, int, int, char *, unsigned, unsigned, int, int);
    int (*PutImage)(Display *, Drawable, GC, XImage *, int, int, int, int, unsigned, unsigned);
    int (*Pending)(Display *);
    int (*NextEvent)(Display *, XEvent *);
    int (*LookupString)(XKeyEvent *, char *, int, KeySym *, XComposeStatus *);
    int (*Sync)(Display *, Bool);
    int (*Flush)(Display *);
    int (*DestroyWindow)(Display *, Window);
    Status (*SendEvent)(Display *, Window, Bool, long, XEvent *);
    XErrorHandler (*SetErrorHandler)(XErrorHandler);
    Bool (*ShmQuery)(Display *);
    XImage *(*ShmCreateImage)(Display *, Visual *, unsigned, int, char *, XShmSegmentInfo *, unsigned, unsigned);
    Status (*ShmAttach)(Display *, XShmSegmentInfo *);
    Status (*ShmDetach)(Display *, XShmSegmentInfo *);
    Status (*ShmPutImage)(Display *, Drawable, GC, XImage *, int, int, int, int, unsigned, unsigned, Bool);
} X;

static Display *dpy;
static Window   xwin;
static GC       xgc;
static Visual  *xvis;
static int      xdepth, xscreen;
static Atom     wmDelete, wmState, wmFull;
static XImage  *ximg;
static XShmSegmentInfo shmi;
static int      useShm, shmActive;
static int      ptrX = -1, ptrY = -1, ptrIn = 0, f1Held = 0;
static int      shmFailed;

static int ShmErrHandler(Display *d, XErrorEvent *e) { (void)d; (void)e; shmFailed = 1; return 0; }

static void X11FreeBuf(void)
{
    Flush();
    if (ximg) { ximg->data = NULL; XDestroyImage(ximg); ximg = NULL; }
    if (shmActive) { X.ShmDetach(dpy, &shmi); X.Sync(dpy, False); shmdt(shmi.shmaddr); shmActive = 0; }
    else free(win.px);
    win.px = NULL;
}

/* (Neu-)Anlage des Fensterpuffers; bevorzugt MIT-SHM (dann ist der Puffer selbst der X-Bildspeicher) */
static int X11AllocBuf(int w, int h)
{
    X11FreeBuf();
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    size_t bytes = (size_t)w * h * 4;
    if (useShm) {
        shmi.shmid = shmget(IPC_PRIVATE, bytes, IPC_CREAT | 0600);
        if (shmi.shmid >= 0) {
            shmi.shmaddr = (char *)shmat(shmi.shmid, NULL, 0);
            if (shmi.shmaddr != (char *)-1) {
                shmi.readOnly = False;
                ximg = X.ShmCreateImage(dpy, xvis, (unsigned)xdepth, ZPixmap, shmi.shmaddr, &shmi, (unsigned)w, (unsigned)h);
                shmFailed = 0;
                XErrorHandler old = X.SetErrorHandler(ShmErrHandler);
                int ok = ximg && X.ShmAttach(dpy, &shmi);
                X.Sync(dpy, False);
                X.SetErrorHandler(old);
                shmctl(shmi.shmid, IPC_RMID, NULL);
                if (ok && !shmFailed) {
                    shmActive = 1;
                    win.px = (uint32_t *)shmi.shmaddr;
                    memset(win.px, 0, bytes);
                } else {
                    if (ximg) { ximg->data = NULL; XDestroyImage(ximg); ximg = NULL; }
                    shmdt(shmi.shmaddr);
                    useShm = 0;
                }
            } else { shmctl(shmi.shmid, IPC_RMID, NULL); useShm = 0; }
        } else useShm = 0;
    }
    if (!shmActive) {
        win.px = (uint32_t *)calloc(1, bytes);
        if (!win.px) return 1;
        ximg = X.CreateImage(dpy, xvis, (unsigned)xdepth, ZPixmap, 0, (char *)win.px, (unsigned)w, (unsigned)h, 32, w * 4);
        if (!ximg) { free(win.px); win.px = NULL; return 1; }
    }
    win.w = w; win.h = h; win.clipOn = 0;
    return 0;
}

#define LOADX(f, sym) do { *(void **)&X.f = dlsym(X.lib, sym); if (!X.f) return 1; } while (0)

static int X11Init(int w, int h, const char *title)
{
    X.lib = dlopen("libX11.so.6", RTLD_NOW);
    if (!X.lib) X.lib = dlopen("libX11.so", RTLD_NOW);
    if (!X.lib) return 1;
    LOADX(Open, "XOpenDisplay"); LOADX(Close, "XCloseDisplay"); LOADX(CreateSimpleWindow, "XCreateSimpleWindow");
    LOADX(StoreName, "XStoreName"); LOADX(SelectInput, "XSelectInput"); LOADX(MapWindow, "XMapWindow");
    LOADX(InternAtom, "XInternAtom"); LOADX(SetWMProtocols, "XSetWMProtocols"); LOADX(CreateGC, "XCreateGC");
    LOADX(FreeGC, "XFreeGC"); LOADX(CreateImage, "XCreateImage"); LOADX(PutImage, "XPutImage");
    LOADX(Pending, "XPending"); LOADX(NextEvent, "XNextEvent"); LOADX(LookupString, "XLookupString");
    LOADX(Sync, "XSync"); LOADX(Flush, "XFlush"); LOADX(DestroyWindow, "XDestroyWindow");
    LOADX(SendEvent, "XSendEvent"); LOADX(SetErrorHandler, "XSetErrorHandler");
    dpy = X.Open(NULL);
    if (!dpy) return 1;
    xscreen = DefaultScreen(dpy);
    xvis = DefaultVisual(dpy, xscreen);
    xdepth = DefaultDepth(dpy, xscreen);
    if (xdepth < 24 || xvis->red_mask != 0xFF0000 || xvis->green_mask != 0xFF00 || xvis->blue_mask != 0xFF) {
        X.Close(dpy); dpy = NULL;
        return 1;     /* nur 24/32-Bit-TrueColor (BGRA) unterstützt */
    }
    xwin = X.CreateSimpleWindow(dpy, DefaultRootWindow(dpy), 0, 0, (unsigned)w, (unsigned)h, 0, 0, 0);
    X.StoreName(dpy, xwin, title ? title : "Panoptycus");
    X.SelectInput(dpy, xwin, KeyPressMask | KeyReleaseMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
                             StructureNotifyMask | EnterWindowMask | LeaveWindowMask | ExposureMask);
    wmDelete = X.InternAtom(dpy, "WM_DELETE_WINDOW", False);
    wmState  = X.InternAtom(dpy, "_NET_WM_STATE", False);
    wmFull   = X.InternAtom(dpy, "_NET_WM_STATE_FULLSCREEN", False);
    X.SetWMProtocols(dpy, xwin, &wmDelete, 1);
    xgc = X.CreateGC(dpy, xwin, 0, NULL);
    X.MapWindow(dpy, xwin);

    /* MIT-SHM nur bei lokaler Anzeige */
    const char *disp = getenv("DISPLAY");
    int local = disp && (disp[0] == ':' || !strncmp(disp, "unix:", 5));
    if (local && !getenv("PANOPTYCUS_NOSHM")) {
        X.ext = dlopen("libXext.so.6", RTLD_NOW);
        if (X.ext) {
            void *sv = X.lib; X.lib = X.ext;
            *(void **)&X.ShmQuery = dlsym(X.ext, "XShmQueryExtension");
            *(void **)&X.ShmCreateImage = dlsym(X.ext, "XShmCreateImage");
            *(void **)&X.ShmAttach = dlsym(X.ext, "XShmAttach");
            *(void **)&X.ShmDetach = dlsym(X.ext, "XShmDetach");
            *(void **)&X.ShmPutImage = dlsym(X.ext, "XShmPutImage");
            X.lib = sv;
            useShm = X.ShmQuery && X.ShmCreateImage && X.ShmAttach && X.ShmDetach && X.ShmPutImage && X.ShmQuery(dpy);
        }
    }
    if (X11AllocBuf(w, h)) { X.Close(dpy); dpy = NULL; return 1; }
    X.Sync(dpy, False);
    return 0;
}

static int KeyFromSym(KeySym ks, const char *buf, int n)
{
    switch (ks) {
        case XK_Return: case XK_KP_Enter: return 10;
        case XK_Escape: return 27;
        case XK_BackSpace: return 8;
        case XK_Tab: return 9;
        case XK_ISO_Left_Tab: return 1001;
        case XK_Up: return 1002;
        case XK_Down: return 1003;
        case XK_Left: return 1004;
        case XK_Right: return 1005;
        default: break;
    }
    if (n >= 1 && (unsigned char)buf[0] >= 32 && (unsigned char)buf[0] < 127) return (unsigned char)buf[0];
    return 0;
}

static void X11Pump(void)
{
    while (X.Pending(dpy)) {
        XEvent e;
        X.NextEvent(dpy, &e);
        switch (e.type) {
            case ConfigureNotify:
                if (e.xconfigure.width != win.w || e.xconfigure.height != win.h)
                    X11AllocBuf(e.xconfigure.width, e.xconfigure.height);
                break;
            case ClientMessage:
                if ((Atom)e.xclient.data.l[0] == wmDelete) SWI_Quit();
                break;
            case MotionNotify: ptrX = e.xmotion.x; ptrY = e.xmotion.y; ptrIn = 1; break;
            case EnterNotify:  ptrX = e.xcrossing.x; ptrY = e.xcrossing.y; ptrIn = 1; break;
            case LeaveNotify:  ptrIn = 0; break;
            case ButtonPress:
            case ButtonRelease: {
                int b = e.xbutton.button, down = e.type == ButtonPress;
                ptrX = e.xbutton.x; ptrY = e.xbutton.y; ptrIn = 1;
                if (b == 1) SWI_Button(0, down);
                else if (b == 3) SWI_Button(1, down);
                else if (b == 2) SWI_Button(2, down);
                else if (down && b == 4) SWI_Wheel(1);
                else if (down && b == 5) SWI_Wheel(-1);
                break;
            }
            case KeyPress: {
                char buf[8]; KeySym ks = 0;
                int n = X.LookupString(&e.xkey, buf, (int)sizeof buf, &ks, NULL);
                if (ks == XK_F1) f1Held = 1;
                int k = KeyFromSym(ks, buf, n);
                if (k) SWI_Key(k);
                break;
            }
            case KeyRelease: {
                char buf[8]; KeySym ks = 0;
                X.LookupString(&e.xkey, buf, (int)sizeof buf, &ks, NULL);
                if (ks == XK_F1) f1Held = 0;
                break;
            }
            default: break;
        }
    }
}

static void X11Present(void)
{
    if (xdepth == 32) {                              /* ARGB-Fenster: nie durchscheinend */
        size_t n = (size_t)win.w * win.h;
        for (size_t i = 0; i < n; i++) win.px[i] |= 0xFF000000u;
    }
    if (shmActive) { X.ShmPutImage(dpy, xwin, xgc, ximg, 0, 0, 0, 0, (unsigned)win.w, (unsigned)win.h, False); X.Sync(dpy, False); }
    else           { X.PutImage(dpy, xwin, xgc, ximg, 0, 0, 0, 0, (unsigned)win.w, (unsigned)win.h); X.Flush(dpy); }
}

static void X11Quit(void)
{
    if (!dpy) return;
    X11FreeBuf();
    X.FreeGC(dpy, xgc);
    X.DestroyWindow(dpy, xwin);
    X.Close(dpy);
    dpy = NULL;
    if (X.ext) dlclose(X.ext);
    if (X.lib) dlclose(X.lib);
    memset(&X, 0, sizeof X);
}

static void X11Fullscreen(int on)
{
    XEvent e;
    memset(&e, 0, sizeof e);
    e.xclient.type = ClientMessage;
    e.xclient.window = xwin;
    e.xclient.message_type = wmState;
    e.xclient.format = 32;
    e.xclient.data.l[0] = on ? 1 : 0;
    e.xclient.data.l[1] = (long)wmFull;
    X.SendEvent(dpy, DefaultRootWindow(dpy), False, SubstructureRedirectMask | SubstructureNotifyMask, &e);
    X.Flush(dpy);
}

#endif /* SW_HAVE_X11 */

/* ---------------------------------------------------------------- */
/* Fenster (SDL-Oberfläche) / Initialisierung                        */
/* ---------------------------------------------------------------- */

static int SdlWinResize(int w, int h)
{
    Flush();
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    uint32_t *px = (uint32_t *)calloc((size_t)w * h, 4);
    if (!px) return 1;
    free(win.px);
    win.px = px; win.w = w; win.h = h; win.clipOn = 0;
    return 0;
}

static int SwInitBackend(void *sdlWindow, int width, int height, const char *title)
{
    memset(&win, 0, sizeof win);
    cur = &win; curId = 0;
    useX11 = 0; sdlWin = NULL;
    if (sdlWindow) {
        sdlWin = (SDL_Window *)sdlWindow;
        if (!SDL_GetWindowSurface(sdlWin)) { sdlWin = NULL; return 1; }
        int w, h;
        SDL_GetWindowSize(sdlWin, &w, &h);
        if (SdlWinResize(w, h)) { sdlWin = NULL; return 1; }
        return 0;
    }
#ifdef SW_HAVE_X11
    if (X11Init(width, height, title) == 0) { useX11 = 1; return 0; }
#else
    (void)width; (void)height; (void)title;
#endif
    return 1;
}

int SW_Init(void *sdlWindow, int width, int height, const char *title)
{
    if (SwInitBackend(sdlWindow, width, height, title)) return 1;
    int n = gThreadsCfg;
    const char *e = getenv("PANOPTYCUS_SW_THREADS");
    if (e && *e) n = atoi(e);
    if (n < 0) { n = SDL_GetCPUCount() / 2; if (n < 2) n = 0; }   /* -1: halbe Anzahl der System-Threads; unter 2 lohnt es nicht (Sofort-Modus) */
    if (n > 64) n = 64;
    PoolStart(n);
    return 0;
}

void SW_SetThreads(int n) { gThreadsCfg = n; }
int  SW_Threads(void) { return P.n; }

int SW_UsesX11(void) { return useX11; }

void SW_Quit(void)
{
    PoolStop();
    for (int i = 0; i < nImgs; i++) free(imgs[i].px);
    free(imgs);
    imgs = NULL; nImgs = capImgs = 0;
#ifdef SW_HAVE_X11
    if (useX11) X11Quit();
    else
#endif
    { free(win.px); win.px = NULL; }
    memset(&win, 0, sizeof win);
    cur = &win; curId = 0; sdlWin = NULL; useX11 = 0;
}

void SW_WindowSize(int *w, int *h)
{
    if (sdlWin) {
        int ww, wh;
        SDL_GetWindowSize(sdlWin, &ww, &wh);
        if (ww > 0 && wh > 0 && (ww != win.w || wh != win.h)) SdlWinResize(ww, wh);
    }
    if (w) *w = cur->w;
    if (h) *h = cur->h;
}

void SW_SetFullscreen(int on)
{
#ifdef SW_HAVE_X11
    if (useX11) { X11Fullscreen(on); return; }
#endif
    if (sdlWin) SDL_SetWindowFullscreen(sdlWin, on ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
}

void SW_Present(void)
{
    Flush();
#ifdef SW_HAVE_X11
    if (useX11) { X11Present(); return; }
#endif
    if (!sdlWin) return;
    SDL_Surface *surf = SDL_GetWindowSurface(sdlWin);
    if (!surf) return;
    if (surf->w != win.w || surf->h != win.h) { SdlWinResize(surf->w, surf->h); return; }
    if (SDL_MUSTLOCK(surf)) SDL_LockSurface(surf);
    Uint32 f = surf->format->format;
    if (f == SDL_PIXELFORMAT_ARGB8888 || f == SDL_PIXELFORMAT_XRGB8888) {
        if (surf->pitch == win.w * 4) memcpy(surf->pixels, win.px, (size_t)win.w * win.h * 4);
        else for (int y = 0; y < win.h; y++)
            memcpy((char *)surf->pixels + (size_t)y * surf->pitch, win.px + (size_t)y * win.w, (size_t)win.w * 4);
    } else {
        SDL_ConvertPixels(win.w, win.h, SDL_PIXELFORMAT_ARGB8888, win.px, win.w * 4, f, surf->pixels, surf->pitch);
    }
    if (SDL_MUSTLOCK(surf)) SDL_UnlockSurface(surf);
    SDL_UpdateWindowSurface(sdlWin);
}

void SW_PumpEvents(void)
{
#ifdef SW_HAVE_X11
    if (useX11) X11Pump();
#endif
}

int SW_PointerX(void)
{
#ifdef SW_HAVE_X11
    if (useX11) return (ptrIn && ptrX >= 0 && ptrX < win.w && ptrY >= 0 && ptrY < win.h) ? ptrX : -1;
#endif
    return -1;
}

int SW_PointerY(void)
{
#ifdef SW_HAVE_X11
    if (useX11) return (ptrIn && ptrX >= 0 && ptrX < win.w && ptrY >= 0 && ptrY < win.h) ? ptrY : -1;
#endif
    return -1;
}

int SW_KeyF1Held(void)
{
#ifdef SW_HAVE_X11
    if (useX11) return f1Held;
#endif
    return 0;
}

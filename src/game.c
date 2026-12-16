#define _POSIX_C_SOURCE 200809L

#include "game.h"
#include "tiles.h"
#include "font5x7.h"
#include "sdl_wrapper.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>

/* ===========================================================================
 * IdleRunner - das Spiel.
 *
 * Ein endlos scrollender Auto-Runner (SuperTux/Mario-Gefuehl), der sich
 * selbst spielt: Der Pinguin laeust automatisch nach rechts, springt Gräben
 * und Stacheln, sammelt Muenzen. Die Welt wird prozedural als Chunk-Tiles
 * generiert (siehe tiles.c - Multi-Thread-Pipeline).
 *
 * Thread-Hygiene: Dieser Datein-State lebt AUSSCHLIESSLICH im Hauptthread.
 * Auf Chunk-Daten wird nur ueber die mutex-geschuetzte API zugegriffen
 * (TileManager_CopyChunk / GetColumn). Gesammelte Muenzen werden als
 * Bitmasken im Hauptthread verwaltet.
 * =========================================================================== */

#define IDLE_PI 3.14159265358979323846

/* --------------------------- Physik-Konstanten --------------------------- */
#define GRAV       1400.0   /* px/s^2 (y zeigt nach OBEN im Weltkoordinaten) */
#define V_BASE      210.0   /* Laufgeschwindigkeit px/s */
#define V_MAX       430.0
#define RAMP_PER_TILE 0.012 /* Geschwindigkeitszuwachs pro Tile DISTANZ */
#define PLAYER_W     20.0
#define JUMP_MIN   340.0
#define JUMP_MAX  1000.0
#define COYOTE_T    0.09    /* s nach dem Bodenverlust noch springbar */
#define BASE_H         5     /* Fallback-Bodenhoehe (Tiles) wenn Chunk fehlt */
#define DAY_LEN     90.0     /* Tag-Nacht-Zyklus in Sekunden */

/* ------------------------------- Globales ------------------------------- */
static int    winW = 1280, winH = 720;

/* --------------------------- Höhen-Skalierung ---------------------------
 * Das Spiel skaliert uniform mit der FensterHÖHE: gS = winH / BASE_WIN_H.
 * Bei 720 px Höhe ist gS = 1 (Originalgröße); bei 1440 px alles 2x usw.
 *
 * - Alle Welt->Bildschirm-Umrechnungen multiplizieren Weltpixel mit gS
 *   (SC() für Längen, SWY() für Höhen über dem Grund). Tiles bleiben
 *   quadratisch; das Gameplay rechnet unverändert in Weltpixeln.
 * - In der Breite wird einfach "erweitert": sichtbar sind winW/gS Weltpixel;
 *   ein breiteres Fenster zeigt mehr Welt (wie bisher, nur skaliert).
 * - Physik, KI und Tile-Pipeline rechnen ausschließlich in Weltpixeln und
 *   wissen nichts von der Fenstergröße -> gameplay-auflösungsunabhängig.
 * ------------------------------------------------------------------------ */
#define BASE_WIN_H 720.0
#define SC(v)   ((int)((v) * gS + 0.5))    /* Welt-Länge -> Bildschirm-Pixel */
#define SWY(wy) ((int)(winH - (wy) * gS))  /* Welthöhe über Grund -> Bildschirm-y */
static double gS = 1.0;                      /* wird pro Frame aus winH gesetzt */

static double camX = 0.0;
static double tNow = 0.0, frameDt = 0.0;
static int debugMode = 0;
static int aiEnabled = 1;
static int probeEnv = 0;
static int64_t debugHazard = -1;
static double fpsEma = 60.0;
static uint64_t worldSeed = 0;
static TileStats tstats;

typedef struct {
    double x, y, vy, speed;   /* x: Welt-px, y: Fusshoehe ueber Weltboden */
    int    grounded;
    double runPhase;
    double squash, stretch;
    int    alive;
    double deathTimer, invuln;
    int64_t deaths, coins;
    double maxX;
    double lastGroundT;
    double jumpLock;
} Player;

static Player P;
static double flashT = 0.0;

/* --------------------------- Chunk-Sicht-Cache ---------------------------
 * Pro Frame werden die sichtbaren Chunks einmal per CopyChunk (mutex-
 * geschuetzt) in diesen Hauptthread-Cache kopiert. Physik + Rendern + KI
 * arbeiten ausschliesslich auf dieser Kopie -> keine weiteren Locks im
 * Game-Loop, keine Race-conditions. */
typedef struct {
    int64_t  idx;
    int      state;      /* 0 = fehlt (Fallback), 1 = Dummy, 2 = echt */
    uint64_t gen;
    uint32_t taken;      /* eingesammelte Muenzen (Bit j) - NUR Hauptthread */
    ChunkData cd;
} Ent;

static Ent ent[32];
static int entN = 0;

static void update_view(void)
{
    const double visW = winW / gS;   /* sichtbare Weltbreite in Weltpixeln */
    int64_t c0 = (int64_t)((camX - 64) / CHUNK_PX_W);
    if (c0 < 0) c0 = 0;
    int64_t c1 = (int64_t)((camX + visW + 64) / CHUNK_PX_W);
    int n = (int)(c1 - c0 + 1);
    if (n > 32) n = 32;

    for (int i = 0; i < n; i++) {
        int64_t c = c0 + i;
        ChunkData cd;
        memset(&ent[i], 0, sizeof ent[i]);
        ent[i].idx = c;
        if (TileManager_CopyChunk(c, &cd)) {
            if (ent[i].gen != cd.gen || ent[i].state != cd.state) ent[i].taken = 0;
            ent[i].gen = cd.gen;
            ent[i].state = cd.state;
            ent[i].cd = cd;
        } else {
            /* Fallback: flacher Boden, damit Welt + Physik lueckenlos sind */
            ent[i].state = 0;
            for (int k = 0; k < CHUNK_COLS; k++) ent[i].cd.height[k] = BASE_H;
        }
    }
    entN = n;
}

/* Hoehe/Stacheln einer Weltspalte (ueber Cache, Fallback bei Luecke).
 * ACHTUNG: ent[i].idx ist der CHUNK-Index, nicht die Weltspalte! */
static int world_col(int64_t c, int *h, int *spike)
{
    if (h) *h = BASE_H;
    if (spike) *spike = 0;
    if (c < 0) return -1;
    int64_t idx = c / CHUNK_COLS;
    int local = (int)(c - idx * CHUNK_COLS);
    for (int i = 0; i < entN; i++) {
        if (ent[i].idx == idx) {
            if (h) *h = ent[i].cd.height[local];
            if (spike) *spike = (ent[i].cd.spikeMask >> local) & 1;
            return ent[i].state;
        }
    }
    return -1;
}

/* ------------------------------- Font 5x7 ------------------------------- */
static int fontImg = 0;
static int gindex[128];

static void init_font(void)
{
    for (int i = 0; i < 128; i++) gindex[i] = -1;
    for (int i = 0; i < FONT5X7_N; i++)
        gindex[(unsigned char)FONT5X7_GLYPHS[i].c] = i;

    int cols = 16;
    int rows = (FONT5X7_N + cols - 1) / cols;
    int w = cols * 5, h = rows * 7;
    unsigned char *px = calloc((size_t)(w * h), 4);
    if (!px) return;
    for (int g = 0; g < FONT5X7_N; g++) {
        const char *rowspec = FONT5X7_GLYPHS[g].rows;
        for (int r = 0; r < 7; r++) {
            /* Zeile r beginnt bei Zeichen 6*r ('/'-separiert) */
            const char *line = rowspec + r * 6;
            for (int cx = 0; cx < 5; cx++) {
                if (line[cx] == '#') {
                    int gx = (g % cols) * 5 + cx;
                    int gy = (g / cols) * 7 + r;
                    unsigned char *p = px + (size_t)(gy * w + gx) * 4;
                    p[0] = p[1] = p[2] = 255; p[3] = 255;
                }
            }
        }
    }
    fontImg = CreateImageFromPixels(w, h, px);
    free(px);
}

static void text(int x, int y, const char *s, int c, int scale)
{
    if (!fontImg) { /* Fallback: nichts zeichnen */ (void)x; (void)y; (void)s; (void)c; (void)scale; return; }
    int cx = x;
    while (*s) {
        unsigned char ch = (unsigned char)*s++;
        if (ch >= 'a' && ch <= 'z') ch -= 32;
        int gi = (ch < 128) ? gindex[ch] : -1;
        if (gi >= 0) {
            int sx = (gi % 16) * 5, sy = (gi / 16) * 7;
            DrawImagePartTint(fontImg, sx, sy, 5, 7, cx, y, 5 * scale, 7 * scale, c);
        }
        cx += 6 * scale;
    }
}

static int textW(const char *s, int scale) { return (int)strlen(s) * 6 * scale; }

/* ----------------------------- Farb-Helfer -----------------------------
 * WICHTIG: Der Wrapper kodiert Farben als int im Format 0xRRGGBBAA
 * (R oben, Alpha im unteren Byte; siehe ColToArgb in sdl_wrapper_sw.c).
 * COL6() konvertiert kompakte 0xRRGGBB-Literale in dieses Format. */
#define COL6(hex) (((hex) << 8) | 0xFF)

static int mixC(int a, int b, double f)
{
    int ra = (a >> 24) & 255, ga = (a >> 16) & 255, ba = (a >> 8) & 255;
    int rb = (b >> 24) & 255, gb = (b >> 16) & 255, bb = (b >> 8) & 255;
    int r = ra + (int)((rb - ra) * f);
    int g = ga + (int)((gb - ga) * f);
    int bl = ba + (int)((bb - ba) * f);
    return (r << 24) | (g << 16) | (bl << 8) | 255;
}

static int shadeC(int c, double f)
{
    int r = (int)(((c >> 24) & 255) * f); if (r > 255) r = 255;
    int g = (int)(((c >> 16) & 255) * f); if (g > 255) g = 255;
    int b = (int)(((c >> 8) & 255) * f);  if (b > 255) b = 255;
    return (r << 24) | (g << 16) | (b << 8) | 255;
}

/* --------------------------- Himmel / Szenerie --------------------------- */
/* Keyframes: [0]=Nacht [1]=Dämmerung [2]=Tag [3]=Abend */
static const int SKY_TOP[4] = { COL6(0x070B1E), COL6(0x40356E), COL6(0x5CA0EC), COL6(0x352A66) };
static const int SKY_BOT[4] = { COL6(0x151A3C), COL6(0xF0905C), COL6(0xACD8F6), COL6(0xF07048) };

static int skyTopC, skyBotC, ambC;
static int grassC, grassHiC, dirtC, dirtDeepC, stoneC, spikeC, trunkC;
static int hillFarC, hillNearC, cloudC;
static double dayF = 1.0, starF = 0.0;

static void update_palette(double t)
{
    double cyc = fmod(t / DAY_LEN, 1.0) * 4.0;       /* 0..4 */
    int i0 = (int)cyc; if (i0 > 3) i0 = 3;
    double f = cyc - i0;
    f = f * f * (3.0 - 2.0 * f);                     /* smoothstep */
    skyTopC = mixC(SKY_TOP[i0], SKY_TOP[(i0 + 1) & 3], f);
    skyBotC = mixC(SKY_BOT[i0], SKY_BOT[(i0 + 1) & 3], f);

    dayF = 0.5 - 0.5 * cos(IDLE_PI * cyc / 2.0);      /* 0 Nacht, 1 Tag */
    dayF = dayF * dayF * (3.0 - 2.0 * dayF);
    starF = 1.0 - dayF;
    double bf = 0.45 + 0.55 * dayF;

    grassC   = shadeC(COL6(0x4CAF39), bf);
    grassHiC = shadeC(COL6(0x6CC24E), bf);
    dirtC    = shadeC(COL6(0x6B4A30), bf);
    dirtDeepC= shadeC(COL6(0x503522), bf);
    stoneC   = shadeC(COL6(0x8A8272), bf);
    spikeC   = shadeC(COL6(0x9AA0AC), bf);
    trunkC   = shadeC(COL6(0x6B4A2F), bf);
    hillFarC = mixC(skyBotC, shadeC(COL6(0x4F7F4A), bf), 0.45);
    hillNearC= mixC(skyBotC, shadeC(COL6(0x39603A), bf), 0.62);
    cloudC   = mixC(COL6(0x39415F), COL6(0xF4F8FC), dayF);
    ambC = (int)(bf * 255); (void)ambC;
}

typedef struct { double u, v, phase; } Star;
static Star stars[140];
typedef struct { double x0, y, sc, spd; } Cloud;
static Cloud clouds[12];

static uint64_t gmix(uint64_t z)
{
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}
static double gs; /*_rng state*/
static double g01(void)
{
    gs += 0x9E3779B97F4A7C15ULL;
    return (double)(gmix(gs) >> 11) * (1.0 / 9007199254740992.0);
}

static void init_scenery(uint64_t seed)
{
    gs = seed ^ 0xC0FFEE123ULL;
    for (int i = 0; i < 140; i++) {
        stars[i].u = g01();
        stars[i].v = g01() * 0.62;
        stars[i].phase = g01() * 2 * IDLE_PI;
    }
    for (int i = 0; i < 12; i++) {
        clouds[i].x0 = g01() * 3000.0;
        clouds[i].y = 50.0 + g01() * 240.0;
        clouds[i].sc = 0.6 + g01() * 1.1;
        clouds[i].spd = 4.0 + g01() * 12.0;
    }
}

static void fillCircle(int cx, int cy, int r, int c)
{
    for (int dy = -r; dy <= r; dy++) {
        double w = sqrt((double)r * r - (double)dy * dy);
        FillRect(cx - (int)w, cy + dy, (int)(2 * w) + 1, 1, c);
    }
}

static void draw_orb(int cx, int cy, int r, int core, int glow)
{
    fillCircle(cx, cy, r + SC(10), glow);
    fillCircle(cx, cy, r + SC(5), RGB((Red(glow) + 255) / 2, (Green(glow) + 255) / 2, (Blue(glow) + 255) / 2));
    fillCircle(cx, cy, r, core);
}

static void draw_starfield(double t)
{
    if (starF < 0.03) return;
    for (int i = 0; i < 140; i++) {
        double sx = fmod(stars[i].u * winW * 1.4 - camX * 0.015, (double)winW);
        if (sx < 0) sx += winW;
        double sy = stars[i].v * winH;
        int a = (int)(starF * (110 + 70 * sin(t * 1.7 + stars[i].phase)));
        if (a < 8) continue;
        int sz = (i % 7 == 0) ? 2 : 1;
        FillRect((int)sx, (int)sy, sz, sz, RGBA(235, 240, 255, a));
    }
}

static void draw_sun_moon(double t)
{
    (void)t;
    double cyc = fmod(t / DAY_LEN, 1.0) * 4.0;
    /* Sonne: sichtbar waehrend "Tag" (cyc 1..3) */
    if (cyc > 0.7 && cyc < 3.3) {
        double prog = (cyc - 1.0) / 2.0;
        if (prog < 0) prog = 0;
        if (prog > 1) prog = 1;
        int sx = (int)(winW * (0.08 + 0.84 * prog));
        int sy = (int)(winH * 0.78 - sin(prog * IDLE_PI) * winH * 0.56);
        int a = (int)(200 * dayF);
        draw_orb(sx, sy, SC(26), RGBA(255, 236, 160, a), RGBA(255, 200, 90, a / 5));
    }
    /* Mond: halbe Phase versetzt */
    double mc = fmod(cyc + 2.0, 4.0);
    if (mc > 0.7 && mc < 3.3) {
        double prog = (mc - 1.0) / 2.0;
        int sx = (int)(winW * (0.08 + 0.84 * prog));
        int sy = (int)(winH * 0.78 - sin(prog * IDLE_PI) * winH * 0.56);
        int a = (int)(210 * starF);
        if (a > 6) draw_orb(sx, sy, SC(18), RGBA(226, 232, 240, a), RGBA(150, 170, 210, a / 5));
    }
}

static const int CLOUD_BLOBS[5][3] = {
    { 0, 0, 22 }, { 20, -6, 15 }, { -22, -4, 14 }, { 8, -13, 13 }, { -8, 7, 16 },
};

static void draw_clouds(double t)
{
    for (int i = 0; i < 12; i++) {
        double sx = fmod(clouds[i].x0 - camX * 0.18 - t * clouds[i].spd, (double)(winW + SC(360))) - SC(180);
        int cy = SC(clouds[i].y);
        int a = 120 + (int)(60 * dayF);
        for (int b = 0; b < 5; b++) {
            int r = SC(CLOUD_BLOBS[b][2] * clouds[i].sc);
            int ox = (int)(sx + CLOUD_BLOBS[b][0] * clouds[i].sc * gS);
            int oy = cy + (int)(CLOUD_BLOBS[b][1] * clouds[i].sc * gS);
            fillCircle(ox, oy, r, RGBA(Red(cloudC), Green(cloudC), Blue(cloudC), a));
        }
    }
}

static void draw_hill_layer(double par, double base, double a1, double a2, double a3, int c, int step)
{
    for (int sx = 0; sx < winW; sx += step) {
        double wx = (camX + sx) * par * 0.01;
        double y = base - (sin(wx * 0.7) * a1 + sin(wx * 0.31 + 1.7) * a2 + sin(wx * 0.13 + 4.2) * a3);
        int yi = (int)y;
        if (yi < 0) yi = 0;
        FillRect(sx, yi, step, winH - yi, c);
    }
}

/* ------------------------------ Partikel ------------------------------ */
typedef struct {
    double x, y, vx, vy, life, maxLife, grav;
    int c, size;
} Part;

static Part parts[600];
static int partCur = 0;

static void spawn_part(double x, double y, double vx, double vy, double life,
                       int c, int size, double grav)
{
    for (int tries = 0; tries < 600; tries++) {
        int i = (partCur + tries) % 600;
        if (parts[i].life <= 0) {
            parts[i].x = x; parts[i].y = y;
            parts[i].vx = vx; parts[i].vy = vy;
            parts[i].life = life; parts[i].maxLife = life;
            parts[i].c = c; parts[i].size = size; parts[i].grav = grav;
            partCur = (i + 1) % 600;
            return;
        }
    }
}

static void burst(double x, double y, int n, double spd, int c, int size, double grav)
{
    for (int i = 0; i < n; i++) {
        double a = g01() * 2 * IDLE_PI;
        double s = spd * (0.3 + g01());
        spawn_part(x, y, cos(a) * s, sin(a) * s, 0.4 + g01() * 0.5, c, size, grav);
    }
}

static void update_parts(double dt)
{
    for (int i = 0; i < 600; i++) {
        if (parts[i].life <= 0) continue;
        parts[i].life -= dt;
        parts[i].vy -= parts[i].grav * dt;
        parts[i].x += parts[i].vx * dt;
        parts[i].y += parts[i].vy * dt;
    }
    /* Ambient-Staubflecken */
    static double ambT = 0;
    ambT -= dt;
    if (ambT <= 0) {
        ambT = 0.22 + g01() * 0.3;
        spawn_part(camX + g01() * (winW / gS), g01() * (winH / gS) * 0.8 + 40,
                   -14.0 - g01() * 10.0, -6.0 - g01() * 8.0,
                   3.5, RGBA(255, 255, 255, 36), 2, 0);
    }
}

static void draw_parts(void)
{
    for (int i = 0; i < 600; i++) {
        if (parts[i].life <= 0) continue;
        double fr = parts[i].life / parts[i].maxLife;
        int a = (int)((parts[i].c & 255) * fr);   /* Alpha liegt im unteren Byte */
        int sz = SC(parts[i].size); if (sz < 1) sz = 1;
        FillRect(SC(parts[i].x - camX), SWY(parts[i].y), sz, sz,
                 (parts[i].c & ~255) | (a & 255));
    }
}

/* --------------------------- Spielzustand --------------------------- */
static void reset_player(void)
{
    memset(&P, 0, sizeof P);
    P.x = 3 * TILE_PX + 6;
    P.y = BASE_H * TILE_PX;
    P.speed = V_BASE;
    P.grounded = 1;
    P.alive = 1;
    P.lastGroundT = 0;
    P.maxX = P.x;
}

static void do_restart(uint64_t newSeed)
{
    worldSeed = newSeed;
    TileManager_Restart(newSeed);
    init_scenery(newSeed);
    reset_player();
    camX = 0;
    memset(ent, 0, sizeof ent);
    entN = 0;
    for (int i = 0; i < 600; i++) parts[i].life = 0;
    printf("[idle] new world seed 0x%016llx\n", (unsigned long long)newSeed);
    fflush(stdout);
}

static void player_die(void)
{
    if (!P.alive) return;
    P.alive = 0;
    P.deathTimer = 0.55;
    P.deaths++;
    flashT = 0.3;
    burst(P.x + PLAYER_W / 2, P.y + 14, 26, 180, RGB(220, 60, 50), 4, 500);
    burst(P.x + PLAYER_W / 2, P.y + 14, 10, 120, RGB(250, 240, 220), 3, 400);
}

static void respawn_player(void)
{
    int64_t c0 = (int64_t)((camX + (winW / gS) * 0.2) / TILE_PX);
    if (c0 < 1) c0 = 1;
    for (int64_t c = c0; c < c0 + 200; c++) {
        int h, sp;
        world_col(c, &h, &sp);
        if (h > 0 && !sp) {
            P.x = (double)(c * TILE_PX) + 6;
            P.y = (double)(h * TILE_PX);
            P.vy = 0;
            P.grounded = 1;
            P.alive = 1;
            P.invuln = 0.8;
            P.jumpLock = 0;
            if (P.x > P.maxX) P.maxX = P.x;
            return;
        }
    }
    /* Not fallback (sollte nie passieren) */
    P.x = camX + (winW / gS) * 0.5;
    P.y = BASE_H * TILE_PX;
    P.vy = 0; P.grounded = 1; P.alive = 1; P.invuln = 0.8;
}

/* ------------------------------- Physik ------------------------------- */
static void physics_step(double dt)
{
    if (P.invuln > 0) P.invuln -= dt;
    if (flashT > 0) flashT -= dt;   /* Todes-Flash ausblenden */
    if (P.jumpLock > 0) P.jumpLock -= dt;
    if (P.squash > 0) P.squash -= dt * 6.0;
    if (P.squash < 0) P.squash = 0;

    if (!P.alive) {
        P.deathTimer -= dt;
        if (P.deathTimer <= 0) respawn_player();
        return;
    }

    /* horizontal: endlos nach rechts */
    double distTiles = P.x / TILE_PX;
    P.speed = V_BASE + distTiles * RAMP_PER_TILE;
    if (P.speed > V_MAX) P.speed = V_MAX;
    P.x += P.speed * dt;
    P.runPhase += P.speed * dt * 0.055;
    if (P.x > P.maxX) P.maxX = P.x;

    /* Laufstaub */
    static double dustT = 0;
    dustT -= dt;
    if (P.grounded && dustT <= 0) {
        dustT = 0.07;
        spawn_part(P.x + 2 + g01() * 6, P.y + 1, -8.0 - g01() * 14.0,
                   14.0 + g01() * 30.0, 0.3 + g01() * 0.15,
                   RGBA(150, 110, 80, 110), 2 + (int)(g01() * 2), 160);
    }

    /* vertikal integrieren */
    double prevY = P.y;
    P.vy -= GRAV * dt;
    P.y += P.vy * dt;

    /* Tragfaehige Oberflaichen unter dem Spieler (Spalten ueberspannend) */
    int64_t cL = (int64_t)floor((P.x + 3) / TILE_PX);
    int64_t cR = (int64_t)floor((P.x + PLAYER_W - 4) / TILE_PX);
    double support = -1;
    for (int64_t c = cL; c <= cR; c++) {
        int h, sp;
        world_col(c, &h, &sp);
        if (h > 0) {
            double s = (double)h * TILE_PX;
            if (s > support) support = s;
        }
    }
    /* Plattformen (one-way): nur beim Fallen */
    double platSup = -1;
    if (P.vy <= 0) {
        for (int i = 0; i < entN; i++) {
            const ChunkData *cd = &ent[i].cd;
            for (int p = 0; p < cd->nPlats; p++) {
                int64_t wx0 = (ent[i].idx * CHUNK_COLS + cd->platCol[p]) * TILE_PX;
                int64_t wx1 = wx0 + (int64_t)cd->platLen[p] * TILE_PX;
                double top = (double)cd->platRow[p] * TILE_PX;
                if (P.x + PLAYER_W - 4 < wx0 || P.x + 4 > wx1) continue;
                if (prevY >= top - 0.5 && P.y <= top && top > platSup) platSup = top;
            }
        }
    }

    double best = -1;
    if (P.vy <= 0) {
        if (support >= 0 && prevY >= support - 0.5 && P.y <= support) best = support;
        if (platSup > best) best = platSup;
    }

    if (best >= 0) {
        if (!P.grounded) {
            /* Landung: Squash + Staub */
            P.squash = 1.0;
            int n = 5;
            for (int i = 0; i < n; i++)
                spawn_part(P.x + g01() * PLAYER_W, best + 1,
                           (g01() - 0.5) * 90, 20 + g01() * 50,
                           0.25 + g01() * 0.2, RGBA(160, 120, 88, 120), 3, 220);
        }
        P.y = best;
        P.vy = 0;
        P.grounded = 1;
        P.lastGroundT = tNow;
    } else if (P.grounded) {
        if (support >= 0 && support >= P.y - 48 && support <= P.y + 48) {
            P.y = support;      /* Bodenhaftung (max. 1 Tile-Stufe) */
            P.vy = 0;
        } else {
            P.grounded = 0;     /*ueber die Kante gelaufen */
        }
    }

    if (!P.grounded && P.vy > 0) P.stretch = 1.0;

    /* Stacheln */
    if (P.invuln <= 0) {
        int64_t sL = (int64_t)floor((P.x + 2) / TILE_PX);
        int64_t sR = (int64_t)floor((P.x + PLAYER_W - 2) / TILE_PX);
        for (int64_t c = sL; c <= sR; c++) {
            int h, sp;
            world_col(c, &h, &sp);
            if (sp && h > 0 && P.y < h * TILE_PX + 18 && P.y > h * TILE_PX - 14) {
                player_die();
                break;
            }
        }
    }

    /* Muenzen einsammeln (Bitmaske pro Chunk - nur Hauptthread) */
    double pcx = P.x + PLAYER_W / 2, pcy = P.y + 14;
    for (int i = 0; i < entN; i++) {
        const ChunkData *cd = &ent[i].cd;
        for (int j = 0; j < cd->nCoins; j++) {
            if (ent[i].taken & (1u << j)) continue;
            int64_t wx = (ent[i].idx * CHUNK_COLS + cd->coinCol[j]) * TILE_PX + 16;
            double wy = (double)cd->coinRow[j] * TILE_PX + 16;
            if (fabs(pcx - (double)wx) < 20 && fabs(pcy - wy) < 40) {
                ent[i].taken |= (1u << j);
                P.coins++;
                burst((double)wx, wy, 6, 90, RGB(240, 200, 70), 3, 260);
            }
        }
    }

    /* Sturz in den Abgrund */
    if (P.y < -48) player_die();

    if (probeEnv) {
        static int pn = 0;
        if (++pn >= 60) {
            pn = 0;
            int64_t fc = (int64_t)floor(P.x / TILE_PX);
            printf("[probe] P.x=%.0f P.y=%.0f grounded=%d cols:", P.x, P.y, P.grounded);
            for (int64_t c = fc - 2; c <= fc + 12; c++) {
                int h, sp; world_col(c, &h, &sp);
                printf(" %d", h);
            }
            printf("\n[probe] entN=%d:", entN);
            for (int i = 0; i < entN && i < 4; i++) {
                printf(" [idx=%lld state=%d h0=%d h8=%d", (long long)ent[i].idx,
                       (int)ent[i].state, (int)ent[i].cd.height[0], (int)ent[i].cd.height[8]);
            }
            printf("]\n");
            /* Manager-Sicht direkt */
            ChunkData probe;
            int64_t midx = fc / CHUNK_COLS;
            if (TileManager_CopyChunk(midx, &probe)) {
                printf("[probe] mgr idx=%lld:", (long long)midx);
                for (int k = 0; k < CHUNK_COLS; k += 4) printf(" %d", (int)probe.height[k]);
                printf("\n");
            } else {
                printf("[probe] mgr idx=%lld COPY_FAILED\n", (long long)midx);
            }
        }
    }
}

/* ------------------------- Auto-Player-KI (Sprung) ------------------------- */
static void ai_update(void)
{
    debugHazard = -1;
    if (!P.alive || !aiEnabled) return;

    int64_t front = (int64_t)((P.x + PLAYER_W) / TILE_PX);
    int64_t hz = -1;
    int hzType = 0, hzLen = 0;
    int prevH = -1;

    for (int i = 1; i <= 14; i++) {
        int64_t c = front + i;
        int h, sp;
        world_col(c, &h, &sp);
        if (h == 0) {
            if (hz < 0) { hz = c; hzType = 1; hzLen = 1; }
            else if (hzType == 1 && c == hz + hzLen) hzLen++;
            prevH = -1;
            continue;
        }
        if (hz < 0) {
            if (sp) { hz = c; hzType = 2; hzLen = 1; break; }
            if (prevH >= 0 && h - prevH >= 2) { hz = c; hzType = 3; hzLen = 1; break; }
        }
        prevH = h;
    }
    debugHazard = hz;
    if (hz < 0) return;

    int groundedNow = P.grounded || (tNow - P.lastGroundT) < COYOTE_T;
    if (!groundedNow || P.jumpLock > 0) return;

    double hzX = (double)(hz * TILE_PX);
    double dist = hzX - (P.x + PLAYER_W);
    if (dist < 0) dist = 0;
    double reach;
    if (hzType == 1) reach = dist + (double)hzLen * TILE_PX + 56;
    else              reach = dist + 2 * TILE_PX + 40;

    double v0 = GRAV * reach / (2.0 * P.speed);
    /* Sprung nur ausloesen, wenn er noch schafft (v0 <= JUMP_MAX) */
    double maxDist = 2.0 * JUMP_MAX * P.speed / GRAV
                   - ((hzType == 1) ? (double)hzLen * TILE_PX : 2 * TILE_PX) - 56;
    double trigger = P.speed * 0.5;
    if (trigger > maxDist) trigger = maxDist;
    if (trigger > 14 * TILE_PX) trigger = 14 * TILE_PX;
    if (trigger < 40) trigger = 40;
    if (dist > trigger) return;

    if (v0 < JUMP_MIN) v0 = JUMP_MIN;
    if (v0 > JUMP_MAX) v0 = JUMP_MAX;

    P.vy = v0;
    P.grounded = 0;
    P.jumpLock = 0.16;
    P.stretch = 1.0;
    for (int i = 0; i < 5; i++)
        spawn_part(P.x + g01() * PLAYER_W, P.y + 2,
                   (g01() - 0.5) * 60, -20 - g01() * 40,
                   0.3, RGBA(170, 130, 95, 110), 3, 200);
}

/* ------------------------------ Rendern ------------------------------ */
static void draw_spikes_col(int sx, int surfY)
{
    int c1 = spikeC, c2 = shadeC(spikeC, 0.62);
    int h = SC(4); if (h < 1) h = 1;
    for (int s = 0; s < 3; s++) {
        int bx = sx + SC(3) + s * SC(10);
        for (int r = 0; r < 5; r++) {
            int w = SC(8 - r); if (w < 1) w = 1;
            FillRect(bx + (SC(8) - w) / 2, surfY - SC(2) - (r + 1) * h, w, h, (r < 2) ? c1 : c2);
        }
        FillRect(bx + SC(3), surfY - SC(22), SC(2), SC(2), RGB(235, 240, 245));
    }
}

static const int FLOWER_C[4] = { COL6(0xE84848), COL6(0xE8C840), COL6(0x6888E8), COL6(0xD868C8) };

static void draw_deco(int type, int sx, int surfY, double t, int64_t worldCol)
{
    switch (type) {
    case 1: { /* Baum */
        int sway = (int)(sin(t * 1.3 + worldCol * 0.9) * 2 * gS);
        FillRect(sx + SC(13), surfY - SC(16), SC(6), SC(16), trunkC);
        FillRect(sx + SC(4) + sway, surfY - SC(34), SC(24), SC(10), shadeC(grassC, 0.8));
        FillRect(sx + SC(7) + sway, surfY - SC(40), SC(18), SC(8), shadeC(grassC, 0.65));
        FillRect(sx + SC(10) + sway, surfY - SC(44), SC(12), SC(6), shadeC(grassC, 0.9));
        break; }
    case 2: /* Busch */
        FillRect(sx + SC(6), surfY - SC(9), SC(20), SC(9), shadeC(grassC, 0.72));
        FillRect(sx + SC(9), surfY - SC(13), SC(14), SC(5), shadeC(grassC, 0.85));
        break;
    case 3: { /* Blume */
        int col = (int)(fabs(sin((double)worldCol * 2.7)) * 4);
        if (col > 3) col = 3;
        FillRect(sx + SC(15), surfY - SC(9), SC(2), SC(9), shadeC(grassC, 0.8));
        FillRect(sx + SC(12), surfY - SC(14), SC(8), SC(6), shadeC(FLOWER_C[col], 0.5 + 0.5 * dayF));
        FillRect(sx + SC(14), surfY - SC(12), SC(4), SC(2), shadeC(COL6(0xF8E878), 0.5 + 0.5 * dayF));
        break; }
    case 4: /* Stein */
        FillRect(sx + SC(8), surfY - SC(7), SC(16), SC(7), stoneC);
        FillRect(sx + SC(10), surfY - SC(9), SC(10), SC(3), shadeC(stoneC, 1.15));
        break;
    case 5: { /* hohes Gras */
        int sway = (int)(sin(t * 2.1 + worldCol) * 2 * gS);
        FillRect(sx + SC(8) + sway, surfY - SC(12), SC(2), SC(12), shadeC(grassC, 0.9));
        FillRect(sx + SC(15) + sway / 2, surfY - SC(15), SC(2), SC(15), shadeC(grassC, 0.75));
        FillRect(sx + SC(22) + sway, surfY - SC(10), SC(2), SC(10), shadeC(grassC, 0.9));
        break; }
    case 6: /* Pilz */
        FillRect(sx + SC(14), surfY - SC(6), SC(4), SC(6), shadeC(COL6(0xE8DCC8), 0.6 + 0.4 * dayF));
        FillRect(sx + SC(10), surfY - SC(11), SC(12), SC(5), shadeC(COL6(0xC83838), 0.6 + 0.4 * dayF));
        FillRect(sx + SC(12), surfY - SC(10), SC(2), SC(2), shadeC(COL6(0xF8F0E0), 0.7 + 0.3 * dayF));
        FillRect(sx + SC(18), surfY - SC(9), SC(2), SC(2), shadeC(COL6(0xF8F0E0), 0.7 + 0.3 * dayF));
        break;
    default: break;
    }
}

static void draw_coin(double cxS, double cyS, double phase, double t)
{
    double wf = fabs(cos(t * 4.5 + phase));
    int w = SC(3 + 11 * wf); if (w < 1) w = 1;
    int bob = SC(sin(t * 3.1 + phase) * 3);
    int x = (int)(cxS - w / 2.0);
    int y = (int)(cyS - SC(8) + bob);
    FillRect(x, y, w, SC(16), RGB(232, 196, 64));
    FillRect(x, y, w, SC(3), RGB(248, 228, 140));
    if (w > SC(8)) FillRect(x + 1, y + SC(4), SC(2), SC(8), RGB(178, 138, 40));
}

static void draw_player(double t)
{
    if (!P.alive) return;
    if (P.invuln > 0 && fmod(t, 0.16) < 0.08) return; /* Respawn-Blinken */

    /* Welt -> Bildschirm: y ist Hoehe ueber Grund, alle Längen * gS */
    double feetS = winH - P.y * gS;
    double bx = (P.x - camX) * gS;
    double pw = PLAYER_W * gS;              /* Spielerbreite auf dem Screen */
    double ph = P.runPhase;
    double legA = (P.grounded ? sin(ph) * 4 : 2.5) * gS;
    double legB = P.grounded ? -legA : 2.5 * gS;
    double bob = (P.grounded ? fabs(sin(ph)) * 2 : 0) * gS;
    double hF = 1.0 - 0.20 * P.squash + (P.grounded ? 0.0 : (P.vy > 0 ? 0.10 : 0.0));
    double wF = 1.0 + 0.16 * P.squash - (P.grounded ? 0.0 : (P.vy > 0 ? 0.05 : 0.0));

    double bodyH = 26 * hF * gS;
    double bodyW = 18 * wF * gS;
    double topY = feetS - bodyH - bob;
    int bodyC = RGB(26, 28, 38);
    int bellyC = RGB(238, 240, 244);
    int beakC = RGB(240, 150, 40);

    /* Schatten */
    if (P.grounded)
        FillRect((int)bx - SC(2), (int)feetS - 1, SC(PLAYER_W) + SC(4), SC(3), RGBA(0, 0, 0, 60));

    /* Koerper + Kopfkoepel */
    FillRect((int)(bx + (pw - bodyW) / 2), (int)topY, (int)bodyW, (int)bodyH + 1, bodyC);
    FillRect((int)(bx + SC(3)), (int)(topY - SC(4)), (int)(bodyW - SC(6)), SC(6), bodyC);
    /* Bauch */
    FillRect((int)(bx + (pw - bodyW * 0.55) / 2), (int)(topY + SC(8)),
             (int)(bodyW * 0.55), (int)(bodyH - SC(11)), bellyC);
    /* Auge */
    int ex = (int)(bx + bodyW - SC(5)), ey = (int)(topY + SC(1));
    FillRect(ex, ey, SC(5), SC(5), RGB(255, 255, 255));
    FillRect(ex + SC(2), ey + SC(1), SC(2), SC(3), RGB(12, 12, 18));
    /* Schnabel (nach rechts) */
    FillRect((int)(bx + bodyW - SC(2)), (int)(topY + SC(6)), SC(7), SC(3), beakC);
    FillRect((int)(bx + bodyW), (int)(topY + SC(9)), SC(4), SC(2), beakC);
    /* Flosse */
    double fs = (P.grounded ? sin(ph) * 3 : (P.vy > 0 ? -4 : 3)) * gS;
    FillRect((int)(bx - SC(1)), (int)(topY + SC(10) + fs), SC(4), SC(9), bodyC);
    /* Fusze */
    FillRect((int)(bx + SC(1) + legA), (int)(feetS - SC(3)), SC(7), SC(4), beakC);
    FillRect((int)(bx + pw - SC(8) + legB), (int)(feetS - SC(3)), SC(7), SC(4), beakC);
}

static int qhist[120];
static int qhistN = 0;

static void draw_hud(void)
{
    char buf[64];
    int scale = 2;

    /* links: Spielstand */
    FillRect(8, 8, 252, 128, RGBA(6, 8, 16, 110));
    text(16, 14, "IDLE RUNNER", RGB(255, 214, 90), scale);
    snprintf(buf, sizeof buf, "DIST %06lld M", (long long)((P.maxX - 96) / TILE_PX));
    text(16, 34, buf, RGB(235, 240, 245), scale);
    snprintf(buf, sizeof buf, "COINS %06lld", (long long)P.coins);
    text(16, 52, buf, RGB(240, 200, 70), scale);
    snprintf(buf, sizeof buf, "SPEED %03.0f PX/S", P.speed);
    text(16, 70, buf, RGB(160, 210, 250), scale);
    snprintf(buf, sizeof buf, "DEATHS %04lld", (long long)P.deaths);
    text(16, 88, buf, RGB(240, 120, 110), scale);
    snprintf(buf, sizeof buf, "FPS %04.0f", fpsEma);
    text(16, 106, buf, RGB(150, 230, 150), scale);

    /* rechts: Tile-Pipeline-Statistik */
    int px = winW - 268;
    FillRect(px, 8, 260, 128, RGBA(6, 8, 16, 110));
    text(px + 8, 14, "TILE PIPELINE", RGB(120, 220, 250), scale);
    snprintf(buf, sizeof buf, "WORKERS %d  QUEUE %d", tstats.workers, tstats.queuedJobs);
    text(px + 8, 34, buf, RGB(235, 240, 245), scale);
    snprintf(buf, sizeof buf, "SLOTS %02d/32  EVICT %llu", tstats.aliveSlots,
           (unsigned long long)tstats.evicted);
    text(px + 8, 52, buf, RGB(235, 240, 245), scale);
    snprintf(buf, sizeof buf, "DUMMY %llu  DONE %llu",
           (unsigned long long)tstats.dummiesMade, (unsigned long long)tstats.jobsDone);
    text(px + 8, 70, buf, RGB(235, 240, 245), scale);
    snprintf(buf, sizeof buf, "STALE %llu  RESTART %llu",
           (unsigned long long)tstats.jobsStale, (unsigned long long)tstats.restarts);
    text(px + 8, 88, buf, RGB(235, 240, 245), scale);
    snprintf(buf, sizeof buf, "SEED 0X%08llX", (unsigned long long)(tstats.seed & 0xFFFFFFFFu));
    text(px + 8, 106, buf, RGB(170, 170, 200), scale);

    /* unten: Hinweis */
    const char *hint = "ESC QUIT / D DEBUG / R NEW WORLD";
    text((winW - textW(hint, scale)) / 2, winH - 22, hint, RGBA(255, 255, 255, 150), scale);

    if (debugMode) {
        /* Chunk-Statusleiste */
        int y = winH - 52;
        for (int i = 0; i < entN && i < 20; i++) {
            int c = ent[i].state == 2 ? RGB(30, 130, 40)
                  : ent[i].state == 1 ? RGB(170, 150, 30)
                                      : RGB(90, 25, 25);
            FillRect(10 + i * 58, y, 54, 14, c);
            char b[16];
            snprintf(b, sizeof b, "%lld", (long long)(ent[i].idx % 1000000));
            text(12 + i * 58, y + 4, b, RGB(240, 240, 240), 1);
        }
        /* Queue-Verlauf */
        for (int i = 0; i < qhistN && i < 120; i++) {
            int v = qhist[(qhistN - 1 - i) % 120];
            int h = v * 5;
            if (h > 60) h = 60;
            FillRect(winW - 10 - i * 3, winH - 60 - h + 8, 2, h, RGBA(120, 220, 250, 160));
        }
        /* KI-Zielmarker */
        if (debugHazard >= 0) {
            int sx = (int)(debugHazard * TILE_PX - camX) + 16;
            int h, sp;
            world_col(debugHazard, &h, &sp);
            int sy = (h > 0) ? winH - h * TILE_PX : winH;
            for (int r = 0; r < 6; r++)
                FillRect(sx - 6 + r, sy - 46 + r * 2, 12 - r * 2, 2, RGB(255, 60, 60));
        }
        /* Spieler-Hitzbox */
        if (P.alive) {
            int hx = (int)(P.x - camX), hy = (int)(winH - P.y);
            DrawLine(hx, hy - 28, hx + (int)PLAYER_W, hy - 28, RGB(0, 255, 120));
            DrawLine(hx, hy, hx + (int)PLAYER_W, hy, RGB(0, 255, 120));
        }
    }
}

static void render(double t)
{
    update_palette(t);

    /* Himmel: 48 Bänder */
    int bands = 48;
    int bh = winH / bands + 1;
    for (int i = 0; i < bands; i++) {
        int c = mixC(skyTopC, skyBotC, (double)i / (bands - 1));
        FillRect(0, i * bh - (i ? 1 : 0), winW, bh + 1, c);
    }
    draw_starfield(t);
    draw_sun_moon(t);
    draw_clouds(t);
    draw_hill_layer(0.22, winH * 0.58, 34 * gS, 22 * gS, 8 * gS, hillFarC, 8);
    draw_hill_layer(0.45, winH * 0.70, 52 * gS, 30 * gS, 10 * gS, hillNearC, 8);

    /* Terrain: sichtbare Chunks (Längen * gS -> skaliert mit der Fensterhöhe) */
    int tw = SC(TILE_PX); if (tw < 1) tw = 1;
    for (int i = 0; i < entN; i++) {
        const ChunkData *cd = &ent[i].cd;
        int64_t baseWx = ent[i].idx * CHUNK_COLS;
        for (int c = 0; c < CHUNK_COLS; c++) {
            int h = cd->height[c];
            if (h <= 0) continue;
            int worldCol = (int)(baseWx + c);
            int sx = SC((double)worldCol * TILE_PX - camX);
            if (sx < -tw || sx > winW) continue;
            int surfY = SWY((double)h * TILE_PX);

            FillRect(sx, surfY, tw, winH - surfY, dirtC);
            if (winH - surfY > SC(96))
                FillRect(sx, surfY + SC(96), tw, winH - surfY - SC(96), dirtDeepC);
            FillRect(sx, surfY, tw, SC(5), grassC);
            FillRect(sx, surfY, tw, SC(2), grassHiC);

            /* Kantenabschattung gegen niedrigere Nachbarn / Gräben */
            int ew = SC(3); if (ew < 1) ew = 1;
            int hl, hr;
            if (world_col((int64_t)worldCol - 1, &hl, NULL) >= 0 && hl >= 0 && hl < h)
                FillRect(sx, surfY, ew, winH - surfY, shadeC(dirtC, 0.55));
            if (world_col((int64_t)worldCol + 1, &hr, NULL) >= 0 && hr >= 0 && hr < h)
                FillRect(sx + tw - ew, surfY, ew, winH - surfY, shadeC(dirtC, 0.55));

            if ((cd->spikeMask >> c) & 1) draw_spikes_col(sx, surfY);
            if (cd->deco[c]) draw_deco(cd->deco[c], sx, surfY, t, worldCol);
        }
        /* Plattformen */
        for (int p = 0; p < cd->nPlats; p++) {
            int x = SC((double)(baseWx + cd->platCol[p]) * TILE_PX - camX);
            int w = SC(cd->platLen[p] * TILE_PX); if (w < 1) w = 1;
            int sy = SWY((double)cd->platRow[p] * TILE_PX);
            FillRect(x, sy, w, SC(8), stoneC);
            FillRect(x, sy, w, SC(3), grassC);
            FillRect(x, sy + SC(8), w, SC(4), RGBA(0, 0, 0, 46));
        }
        /* Muenzen (nur nicht eingesammelte) */
        for (int j = 0; j < cd->nCoins; j++) {
            if (ent[i].taken & (1u << j)) continue;
            double cxS = SC((double)(baseWx + cd->coinCol[j]) * TILE_PX + 16 - camX);
            double cyS = SWY((double)cd->coinRow[j] * TILE_PX + 16);
            if (cxS < -SC(32) || cxS > winW + SC(32)) continue;
            draw_coin(cxS, cyS, cd->coinCol[j] * 0.7 + cd->coinRow[j] * 1.3, t);
        }
    }

    draw_player(t);
    draw_parts();

    /* Death-Flash */
    if (flashT > 0) {
        FillRect(0, 0, winW, winH, RGBA(255, 240, 235, (int)(200 * flashT / 0.3)));
    }

    draw_hud();
}

/* ------------------------------ Hauptloop ------------------------------ */
void GameMain(const GameConfig *cfg)
{
    worldSeed = cfg->seed;
    if (!worldSeed)
        worldSeed = (uint64_t)time(NULL) ^ ((uint64_t)getpid() << 32) ^ 0x9E3779B97F4A7C15ULL;

    winW = WindowWidth();
    winH = WindowHeight();
    gS = winH / BASE_WIN_H;          /* Höhen-Skalierung: 1.0 bei 720px Höhe */
    if (gS < 0.2) gS = 0.2;

    {
        const char *e = getenv("IDLE_RUNNER_NOAI");
        if (e && e[0] == '1') aiEnabled = 0;
        const char *ed = getenv("IDLE_RUNNER_DEBUG");
        if (ed && ed[0] == '1') debugMode = 1;
        const char *ep = getenv("IDLE_RUNNER_PROBE");
        if (ep && ep[0] == '1') probeEnv = 1;
    }
    if (!cfg->ai) aiEnabled = 0;
    if (cfg->debug) debugMode = 1;

    init_font();
    init_scenery(worldSeed);
    TileManager_Start(cfg->workers, worldSeed, winW);
    if (cfg->fps > 0) SetFrameLimit(cfg->fps);

    reset_player();
    printf("[idle] IdleRunner start: seed=0x%016llx workers=%d software=%d %dx%d\n",
           (unsigned long long)worldSeed, cfg->workers, cfg->software, winW, winH);
    fflush(stdout);

    /* Screenshots? */
    char shotPath[512];
    int doShots = 0;
    if (cfg->shots && cfg->shots[0]) {
        mkdir(cfg->shots, 0755); /* fehlt ok, existiert ok */
        doShots = 1;
    }

    double t0 = GetTimeSeconds();
    double prev = t0, acc = 0.0;
    const double H = 1.0 / 120.0;
    int quit = 0;
    int reqViewW = 0;                   /* letzte an den Manager gemeldete Fensterbreite */
    int64_t shotI = 0;
    double lastShot = -1e9;
    qhistN = 0;

    while (!quit && !ShouldQuit()) {
        double now = GetTimeSeconds();
        double dt = now - prev;
        prev = now;
        if (dt < 0) dt = 0;
        if (dt > 0.05) dt = 0.05;
        tNow = now - t0;
        frameDt = dt;

        winW = WindowWidth();
        winH = WindowHeight();
        gS = winH / BASE_WIN_H;          /* Spiel skaliert mit der Fensterhöhe */
        if (gS < 0.2) gS = 0.2;
        if (winW != reqViewW) {           /* Generierungsgrenze folgt der Breite */
            TileManager_SetViewW(winW);
            reqViewW = winW;
        }

        /* Eingabe */
        int k = GetKey();
        if (k) {
            if (k == 27 || k == 'q' || k == 'Q') quit = 1;
            else if (k == 'd' || k == 'D') debugMode = !debugMode;
            else if (k == 'r' || k == 'R') {
                uint64_t ns = (uint64_t)time(NULL) * 0x9E3779B97F4A7C15ULL ^
                              ((uint64_t)rand() << 32);
                do_restart(ns);
            }
            ClearKey();
        }

        /* Welt: Sicht aktualisieren, neue Tiles anfordern */
        update_view();
        TileManager_Request((int64_t)camX);

        /* KI + Physik (feste Substeps) */
        ai_update();
        acc += dt;
        int steps = 0;
        while (acc >= H && steps < 10) {
            physics_step(H);
            acc -= H;
            steps++;
        }
        if (steps >= 10) acc = 0;
        update_parts(dt);

        /* Kamera: monoton nach rechts (kein Backtracking).
         * Sichtbare Weltbreite = winW/gS; der Spieler bleibt bei 35% des Fensters. */
        double target = P.x - (winW / gS) * 0.35;
        if (target > camX) camX = target;

        if (dt > 0) {
            double f = 1.0 / dt;
            if (f > 240) f = 240;
            fpsEma = fpsEma * 0.93 + f * 0.07;
        }
        TileManager_Stats(&tstats);
        qhist[qhistN % 120] = tstats.queuedJobs;
        qhistN++;

        /* Zeichnen */
        DrawOutput(0);
        render(tNow);
        FlipBuffers();

        /* Screenshots + Logzeile */
        if (doShots && tNow - lastShot >= 5.0) {
            lastShot = tNow;
            snprintf(shotPath, sizeof shotPath, "%s/idle_%05d.bmp", cfg->shots, (int)shotI);
            if (SaveScreenshot(shotPath) == 0) {
                printf("[idle] t=%6.1f dist=%lld coins=%lld deaths=%lld fps=%3.0f "
                       "workers=%d queue=%d done=%llu evict=%llu slots=%d shot=%s\n",
                       tNow, (long long)((P.maxX - 96) / TILE_PX),
                       (long long)P.coins, (long long)P.deaths, fpsEma,
                       tstats.workers, tstats.queuedJobs,
                       (unsigned long long)tstats.jobsDone,
                       (unsigned long long)tstats.evicted, tstats.aliveSlots, shotPath);
                fflush(stdout);
            }
            shotI++;
        }
        if (cfg->maxSec > 0 && tNow >= cfg->maxSec) quit = 1;
    }

    TileManager_Stop();
    printf("[idle] bye. dist=%lld coins=%lld deaths=%lld\n",
           (long long)((P.maxX - 96) / TILE_PX), (long long)P.coins, (long long)P.deaths);
    fflush(stdout);
}
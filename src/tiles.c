#include "tiles.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ===========================================================================
 * IdleRunner - tile/chunk world with a threadscape generation pipeline.
 *
 * Architektur (siehe tiles.h):
 *
 *   Hauptthread                Manager-Thread                Worker-Pool
 *   TileManager_Request() ->   Befehlsqueue               ->  Jobqueue
 *                              - DUMMY-Tile sofort anlegen    - echte Generierung
 *                              - links eviction                - publish unter
 *                              - Jobs an Worker schieben         Slot-Mutex
 *
 * Thread-Sicherheit:
 *   - Generierung ist eine REINE Funktion (seed, chunkIndex): kein geteilter
 *     mutable Zustand wähend der Generierung.
 *   - Alle Mutationen am Slot-Tabelle laufen unter dem jeweiligen Slot-Mutex.
 *     Es wird nie gleichzeitig mehr als ein Slot-Mutex gehalten -> kein
 *     Deadlock, keine Race auf ChunkData.
 *   - Genera…n-Check bei der Veröffentlichung: veraltete Jobs (Restart oder
 *     Eviction dazwischen) werden verworfen statt falscher Daten zu veröffentlichen.
 *   - Zaehler/Statistiken sind atomar.
 * =========================================================================== */

/* ----------------------------- RNG: splitmix64 --------------------------- */

static uint64_t mix64(uint64_t z)
{
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

/* Deterministischer Seed pro Chunk: reine Funktion (weltSeed, chunkIndex). */
static uint64_t chunk_seed(uint64_t seed, int64_t idx)
{
    return mix64(seed ^ ((uint64_t)idx * 0x9E3779B97F4A7C15ULL) ^
                     0xD6E8FEB86659FD93ULL);
}

typedef struct { uint64_t s; } Rng;

static uint64_t rng_next(Rng *r)
{
    r->s += 0x9E3779B97F4A7C15ULL;
    return mix64(r->s);
}

static double rng_f(Rng *r) /* [0,1) */
{
    return (double)(rng_next(r) >> 11) * (1.0 / 9007199254740992.0);
}

static int rng_range(Rng *r, int lo, int hi) /* inklusiv; hi<lo -> lo */
{
    if (hi <= lo) return lo;
    return lo + (int)(rng_next(r) % (uint64_t)(hi - lo + 1));
}

/* --------------------- Geländebildung (reine Funktion) ------------------
 * 1D Value-Noise aus zwei Octaven; Amplituden/Perioden sind so gewaehlt,
 * dass die maximale Steigung ~1 Hoeheinheit pro Spalte betraegt (behbare
 * Geländeform, gelegentliche 2er-Stufen, die der Auto-Player springt).
 * Da height nur von (seed, worldCol) abhaengt, stimmen Chunk-Grenzen
 * zwischen benachbarten Chunks exakt ueberein - auch wenn verschiedene
 * Worker-Threads parallel generieren. */

static double hash01(uint64_t seed, int64_t i)
{
    uint64_t z = mix64(seed ^ ((uint64_t)i * 0xD1342543DE8EC625ULL));
    return (double)(z >> 11) * (1.0 / 9007199254740992.0);
}

static double vnoise1(uint64_t seed, double x, double period)
{
    double xf = x / period;
    double i0 = floor(xf);
    double f = xf - i0;
    double s = f * f * (3.0 - 2.0 * f); /* smoothstep */
    double a = hash01(seed, (int64_t)i0);
    double b = hash01(seed, (int64_t)i0 + 1);
    return a + (b - a) * s;
}

#define TERRAIN_SEED2 0x517CC1B727220A95ULL

static int terrain_height(uint64_t seed, int64_t col)
{
    double x = (double)col;
    double h = 5.0
        + 4.0 * (vnoise1(seed, x, 12.0) - 0.5)
        + 2.0 * (vnoise1(seed ^ TERRAIN_SEED2, x, 6.0) - 0.5);
    int hi = (int)round(h);
    if (hi < 1) hi = 1;
    if (hi > WORLD_ROWS - 6) hi = WORLD_ROWS - 6;
    return hi;
}

/* --------------------------- Chunk-Generierung ---------------------------
 * Reine Funktion: füllt cd ausschliesslich aus (seed, idx). Laedt keinen
 * gemeinsamen Zustand. Wird ausschliesslich in Worker-Threads aufgerufen
 * (und damit nie parallel fuer denselben Chunk). */

static void gen_chunk(uint64_t seed, int64_t idx, ChunkData *cd)
{
    Rng r = { chunk_seed(seed, idx) };
    memset(cd, 0, sizeof *cd);
    cd->index = idx;
    cd->seed = seed;
    cd->state = 2;

    /* Schwierigkeit rampet berueicksichtigt die Chunk-Index (Distanz):
     * ~600 Chunks (~19k Tiles) bis zum maximum. */
    double diff = idx <= 0 ? 0.0 : (idx >= 600 ? 1.0 : (double)idx / 600.0);

    /* --- Gräben: Runs von 1..4 Spalten, nur in lokalen Spalten 3..12,
     * gegenseitiger Abstand >= 4, Chunk-Raender (0..2, 13..15) immer fest.
     * Dadurch: zwischen zwei Graben-Runs (auch chunk-uebergreifend) liegen
     * immer >= 6 feste Spalten -> immer springsbar. --- */
    uint16_t gaps = 0;
    double gc = 0.12 + 0.50 * diff;
    int nGaps = 0;
    if (rng_f(&r) < gc) nGaps = 1;
    if (nGaps == 1 && rng_f(&r) < 0.25 + 0.35 * diff) nGaps = 2;

    for (int g = 0; g < nGaps; g++) {
        double lr = rng_f(&r);
        int len = lr < 0.45 ? 1 : lr < 0.72 ? 2 : lr < 0.90 ? 3 : 4;
        for (int tries = 0; tries < 12; tries++) {
            int s = rng_range(&r, 3, 12);
            if (s + len - 1 > 12) continue;
            int ok = 1;
            for (int c = s - 4; c <= s + len + 3; c++) {
                if (c >= 0 && c < 16 && (gaps & (1u << c))) { ok = 0; break; }
            }
            if (!ok) continue;
            for (int c = s; c < s + len; c++) gaps |= (1u << c);
            break;
        }
    }

    /* --- Bodenhöhen: reine Funktion der Weltspalte (siehe oben) --- */
    for (int c = 0; c < CHUNK_COLS; c++) {
        int h = terrain_height(seed, idx * CHUNK_COLS + c);
        if (gaps & (1u << c)) h = 0;
        cd->height[c] = (int16_t)h;
    }

    /* --- Stacheln: nie in Naehe von Gräben (Landeplatz-Sicherheit) --- */
    double ps = 0.004 + 0.05 * diff;
    for (int c = 0; c < CHUNK_COLS; c++) {
        if (cd->height[c] <= 0) continue;
        int nearGap = 0;
        for (int d = -2; d <= 2; d++) {
            int cc = c + d;
            if (cc >= 0 && cc < 16 && (gaps & (1u << cc))) { nearGap = 1; break; }
        }
        if (!nearGap && rng_f(&r) < ps) cd->spikeMask |= (1u << c);
    }

    /* --- Deko: nur auf festem, stachel freiem Boden --- */
    for (int c = 0; c < CHUNK_COLS; c++) {
        if (cd->height[c] <= 0 || ((cd->spikeMask >> c) & 1)) continue;
        double x = rng_f(&r);
        cd->deco[c] = x < 0.045 ? 1 : /* Baum */
                      x < 0.100 ? 2 : /* Busch */
                      x < 0.180 ? 3 : /* Blume */
                      x < 0.210 ? 4 : /* Stein */
                      x < 0.320 ? 5 : /* hohes Gras */
                      x < 0.345 ? 6 : /* Pilz */
                                0;
    }

    int maxH = 1;
    for (int c = 0; c < CHUNK_COLS; c++)
        if (cd->height[c] > maxH) maxH = cd->height[c];

    /* --- Plattformen: manchmal über Gräben (hohe Alternative + Muenzen),
     * manchmal frei schwebend --- */
    for (int c = 0; c < CHUNK_COLS && cd->nPlats < PLATS_PER_CHUNK; c++) {
        if ((gaps & (1u << c)) && !(c > 0 && (gaps & (1u << (c - 1))))) {
            /* Graben-Anfang gefunden; Lauf laenge bestimmen */
            int len = 0;
            while (c + len < 16 && (gaps & (1u << (c + len)))) len++;
            if (rng_f(&r) < 0.30 + 0.25 * diff) {
                int sc = c - 1 > 0 ? c - 1 : 0;
                int slen = len + 2;
                if (sc + slen > CHUNK_COLS) slen = CHUNK_COLS - sc;
                cd->platCol[cd->nPlats] = (int16_t)sc;
                cd->platLen[cd->nPlats] = (int16_t)slen;
                cd->platRow[cd->nPlats] = (int16_t)(maxH + 3 + rng_range(&r, 0, 1));
                cd->nPlats++;
            }
        }
    }
    if (rng_f(&r) < 0.22 && cd->nPlats < PLATS_PER_CHUNK) {
        int len = rng_range(&r, 2, 4);
        int sc = rng_range(&r, 2, 13 - len);
        cd->platCol[cd->nPlats] = (int16_t)sc;
        cd->platLen[cd->nPlats] = (int16_t)len;
        cd->platRow[cd->nPlats] = (int16_t)(maxH + 3 + rng_range(&r, 0, 3));
        cd->nPlats++;
    }

    /* --- Muenzen --- */
    /* 1) Bogen ueber jedem Graben (parabolisch, dem Sprung folgend) */
    for (int c = 0; c < CHUNK_COLS && cd->nCoins < COINS_PER_CHUNK; c++) {
        if ((gaps & (1u << c)) && !(c > 0 && (gaps & (1u << (c - 1))))) {
            int len = 0;
            while (c + len < 16 && (gaps & (1u << (c + len)))) len++;
            int hL = c - 1 >= 0 ? cd->height[c - 1] : 1;
            int hR = c + len < 16 ? cd->height[c + len] : 1;
            int base = hL > hR ? hL : hR;
            int n = len + 2;
            if (n > 5) n = 5;
            for (int j = 0; j < n && cd->nCoins < COINS_PER_CHUNK; j++) {
                double t = n > 1 ? (double)j / (double)(n - 1) : 0.5;
                int col = c - 1 + (int)round(t * (len + 1));
                if (col < 0) col = 0;
                if (col > 15) col = 15;
                int row = base + 1 + (int)round(3.0 * sin(M_PI * t));
                if (row > WORLD_ROWS - 1) row = WORLD_ROWS - 1;
                cd->coinCol[cd->nCoins] = (int16_t)col;
                cd->coinRow[cd->nCoins] = (int16_t)row;
                cd->nCoins++;
            }
        }
    }
    /* 2) Reihen ueber festem Boden */
    if (rng_f(&r) < 0.55 && cd->nCoins < COINS_PER_CHUNK - 3) {
        int c0 = rng_range(&r, 1, 14);
        /* erste feste Spalte mit Boden suchen */
        for (int c = c0; c < 15; c++) {
            if (cd->height[c] > 0 && !((cd->spikeMask >> c) & 1)) {
                int row = cd->height[c] + 1 + rng_range(&r, 0, 1);
                if (row > WORLD_ROWS - 1) row = WORLD_ROWS - 1;
                for (int j = 0; j < 3 && cd->nCoins < COINS_PER_CHUNK; j++) {
                    int col = c + j;
                    if (col > 15) break;
                    cd->coinCol[cd->nCoins] = (int16_t)col;
                    cd->coinRow[cd->nCoins] = (int16_t)row;
                    cd->nCoins++;
                }
                break;
            }
        }
    }
    /* 3) Linien ueber Plattformen */
    for (int p = 0; p < cd->nPlats && cd->nCoins < COINS_PER_CHUNK; p++) {
        int n = cd->platLen[p];
        if (n > 3) n = 3;
        int row = cd->platRow[p] + 1;
        if (row > WORLD_ROWS - 1) row = WORLD_ROWS - 1;
        for (int j = 0; j < n && cd->nCoins < COINS_PER_CHUNK; j++) {
            int col = cd->platCol[p] + 1 + j;
            if (col > 15) break;
            cd->coinCol[cd->nCoins] = (int16_t)col;
            cd->coinRow[cd->nCoins] = (int16_t)row;
            cd->nCoins++;
        }
    }
}

/* ------------------------------- Queues -------------------------------- */

typedef struct JobNode {
    struct JobNode *next;
    int64_t index;
    uint64_t gen;
    uint64_t seed;
} JobNode;

typedef enum { CMD_REQUEST = 0, CMD_RESTART = 1 } CmdType;

typedef struct CmdNode {
    struct CmdNode *next;
    CmdType type;
    int64_t camX;
    uint64_t seed;
} CmdNode;

/* --------------------------- Globaler Zustand ---------------------------- */

typedef struct {
    pthread_mutex_t mx;        /* schützt ALLE Felder dieses Slots       */
    _Atomic int state;         /* 0 = frei, 1 = Dummy, 2 = echt        */
    _Atomic uint64_t gen;      /* Generierung (invalidiert alte Jobs)   */
    ChunkData *data;           /* NULL wenn frei; gehört dem Slot       */
    _Atomic int64_t index;     /* Chunk-Index im Slot, -1 wenn frei    */
} Slot;

static Slot g_slots[CHUNK_SLOTS] = {
    [0 ... CHUNK_SLOTS - 1] = { PTHREAD_MUTEX_INITIALIZER, 0, 0, NULL, -1 },
};

static struct {
    /* Befehle: Hauptthread -> Manager */
    pthread_mutex_t cmdMx;
    pthread_cond_t cmdCv;
    CmdNode *cmdHead, *cmdTail;

    /* Jobs: Manager -> Worker-Pool */
    pthread_mutex_t jobMx;
    pthread_cond_t jobCv;
    JobNode *jobHead, *jobTail;
    _Atomic int jobCount;

    pthread_t managerTh;
    pthread_t *workers;
    int nWorkers;

    _Atomic int running;
    _Atomic uint64_t seed;
    _Atomic int viewW;            /* sichtbare Breite; main-Thread kann sie
                                     zur Laufzeit ändern (Fensterresize) ->
                                     Generierungsgrenze folgt sofort */

    /* Manager-lokal (nur Manager-Thread schreibt): */
    int64_t lowestAlive;

    /* Statistiken (atomar, Main-Thread liest): */
    _Atomic int64_t stLowest;
    _Atomic int64_t stHighest;
    _Atomic uint64_t stJobsDone, stJobsStale, stDummies, stEvicted, stRestarts;
} G = {
    .cmdMx = PTHREAD_MUTEX_INITIALIZER,
    .cmdCv = PTHREAD_COND_INITIALIZER,
    .jobMx = PTHREAD_MUTEX_INITIALIZER,
    .jobCv = PTHREAD_COND_INITIALIZER,
    .running = 0,
    .viewW = 1280,
};

/* ------------------------------ Queue-OPs ------------------------------- */

static void push_cmd(CmdType type, int64_t camX, uint64_t seed)
{
    CmdNode *n = malloc(sizeof *n);
    if (!n) return;
    n->type = type;
    n->camX = camX;
    n->seed = seed;
    n->next = NULL;
    pthread_mutex_lock(&G.cmdMx);
    if (G.cmdTail) G.cmdTail->next = n;
    else G.cmdHead = n;
    G.cmdTail = n;
    pthread_cond_signal(&G.cmdCv);
    pthread_mutex_unlock(&G.cmdMx);
}

static void push_job(int64_t idx, uint64_t gen)
{
    JobNode *n = malloc(sizeof *n);
    if (!n) return;
    n->index = idx;
    n->gen = gen;
    n->seed = atomic_load(&G.seed);
    n->next = NULL;
    pthread_mutex_lock(&G.jobMx);
    if (G.jobTail) G.jobTail->next = n;
    else G.jobHead = n;
    G.jobTail = n;
    atomic_fetch_add(&G.jobCount, 1);
    pthread_cond_signal(&G.jobCv);
    pthread_mutex_unlock(&G.jobMx);
}

/* Blockiert bis ein Job da ist; liefert NULL wenn gestoppt wurde. */
static JobNode *pop_job(void)
{
    pthread_mutex_lock(&G.jobMx);
    while (!G.jobHead && atomic_load(&G.running))
        pthread_cond_wait(&G.jobCv, &G.jobMx);
    JobNode *n = G.jobHead;
    if (n) {
        G.jobHead = n->next;
        if (!G.jobHead) G.jobTail = NULL;
        atomic_fetch_sub(&G.jobCount, 1);
    }
    pthread_mutex_unlock(&G.jobMx);
    return n;
}

/* --------------------------- Manager-Thread ----------------------------- */

/* Legt ein DUMMY-Chunk an: sofort, billig - nur Geländebildung über die
 * gleiche pure Funktion wie die echten Worker. Keine Gräben/Stacheln/Münzen.
 * Damit kann der Hauptthread sofort weiterlaufen; die echten Daten kommen
 * asynchron aus dem Worker-Pool. */
static ChunkData *make_dummy(int64_t idx, uint64_t gen, uint64_t seed)
{
    ChunkData *cd = calloc(1, sizeof *cd);
    if (!cd) return NULL;
    cd->index = idx;
    cd->seed = seed;
    cd->gen = gen;
    cd->state = 1;
    for (int c = 0; c < CHUNK_COLS; c++)
        cd->height[c] = (int16_t)terrain_height(seed, idx * CHUNK_COLS + c);
    return cd;
}

/* Stellt sicher, dass alle Chunks im Bereich um camX existieren (oder auf dem
 * Weg sind), und verwirft links ausgerollte Chunks. Laeuft NUR im Manager. */
static void ensure_range(int64_t camX)
{
    if (camX < 0) camX = 0;
    const int64_t W = CHUNK_PX_W;

    int64_t first = (camX - 2 * W) / W;
    if (first < 0) first = 0;
    int64_t last = (camX + atomic_load(&G.viewW) + 3 * W) / W; /* ~1,5 Bilder lookahead;
                                     viewW ist atomar -> folgt live der Fensterbreite */

    uint64_t seed = atomic_load(&G.seed);
    for (int64_t c = first; c <= last; c++) {
        Slot *s = &g_slots[c % CHUNK_SLOTS];
        pthread_mutex_lock(&s->mx);
        int need = (atomic_load(&s->index) != c) || (atomic_load(&s->state) == 0);
        if (need) {
            uint64_t gen = atomic_fetch_add(&s->gen, 1) + 1;
            ChunkData *d = make_dummy(c, gen, seed);
            if (d) {
                free(s->data);
                s->data = d;
                atomic_store(&s->state, 1);
                atomic_store(&s->index, c);
                push_job(c, gen);
                atomic_fetch_add(&G.stDummies, 1);
                if (c > atomic_load(&G.stHighest)) atomic_store(&G.stHighest, c);
            }
        }
        pthread_mutex_unlock(&s->mx);
    }

    /* Eviction: Chunks, deren rechte Kante laenger als 1 Chunkbild zurueck
     * liegt, werden verworfen (kein Backtracking). */
    int64_t evictUpTo = (camX - 3 * W) / W;
    while (G.lowestAlive <= evictUpTo) {
        Slot *s = &g_slots[G.lowestAlive % CHUNK_SLOTS];
        pthread_mutex_lock(&s->mx);
        if (atomic_load(&s->index) == G.lowestAlive && atomic_load(&s->state) != 0) {
            free(s->data);
            s->data = NULL;
            atomic_store(&s->state, 0);
            atomic_fetch_add(&s->gen, 1); /* invalidiere ggf. offene Jobs */
            atomic_store(&s->index, -1);
            atomic_fetch_add(&G.stEvicted, 1);
        }
        pthread_mutex_unlock(&s->mx);
        G.lowestAlive++;
    }
    atomic_store(&G.stLowest, G.lowestAlive);
}

static void *manager_main(void *arg)
{
    (void)arg;
    while (atomic_load(&G.running)) {
        pthread_mutex_lock(&G.cmdMx);
        while (!G.cmdHead && atomic_load(&G.running))
            pthread_cond_wait(&G.cmdCv, &G.cmdMx);
        CmdNode *list = G.cmdHead;
        G.cmdHead = G.cmdTail = NULL;
        pthread_mutex_unlock(&G.cmdMx);

        /* Kommandos zusammenfassen: Request -> max camX; Restart -> letzter
         * Seed. Damit kann der Hauptthread beliebig oft pro Frame anfragen. */
        int64_t maxCam = -1;
        uint64_t newSeed = 0;
        int doRestart = 0;
        for (CmdNode *n = list; n;) {
            CmdNode *next = n->next;
            if (n->type == CMD_REQUEST) {
                if (n->camX > maxCam) maxCam = n->camX;
            } else if (n->type == CMD_RESTART) {
                doRestart = 1;
                newSeed = n->seed;
            }
            free(n);
            n = next;
        }

        if (doRestart) {
            atomic_store(&G.seed, newSeed);
            for (int i = 0; i < CHUNK_SLOTS; i++) {
                Slot *s = &g_slots[i];
                pthread_mutex_lock(&s->mx);
                free(s->data);
                s->data = NULL;
                atomic_store(&s->state, 0);
                atomic_store(&s->gen, atomic_load(&s->gen) + 1);
                atomic_store(&s->index, -1);
                pthread_mutex_unlock(&s->mx);
            }
            G.lowestAlive = 0;
            atomic_store(&G.stLowest, 0);
            atomic_store(&G.stHighest, -1);
            atomic_fetch_add(&G.stRestarts, 1);
        }
        if (maxCam >= 0) ensure_range(maxCam);
    }
    return NULL;
}

/* ---------------------------- Worker-Threads ---------------------------- */

static void *worker_main(void *arg)
{
    (void)arg;
    while (atomic_load(&G.running)) {
        JobNode *j = pop_job();
        if (!j) continue; /* running auf 0 */

        /* Echte Generierung: reine Funktion, kein geteilter Zustand. */
        ChunkData *cd = malloc(sizeof *cd);
        if (!cd) { free(j); continue; }
        gen_chunk(j->seed, j->index, cd);
        cd->gen = j->gen;

        /* Oeffentlich-Machen unter Slot-Mutex - nur wenn die Generation noch
         * aktuell ist (kein Restart/Eviction dazwischen). */
        Slot *s = &g_slots[j->index % CHUNK_SLOTS];
        pthread_mutex_lock(&s->mx);
        if (atomic_load(&s->index) == j->index &&
            atomic_load(&s->gen) == j->gen &&
            atomic_load(&s->state) != 0) {
            ChunkData *old = s->data;
            s->data = cd;
            atomic_store(&s->state, 2);
            free(old);
            atomic_fetch_add(&G.stJobsDone, 1);
        } else {
            atomic_fetch_add(&G.stJobsStale, 1);
        }
        pthread_mutex_unlock(&s->mx);
        free(j);
    }
    return NULL;
}

/* --------------------------- Oeffentliche API --------------------------- */

void TileManager_Start(int nWorkers, uint64_t seed, int viewW)
{
    if (atomic_load(&G.running)) return;
    if (viewW <= 0) viewW = 1280;
    atomic_store(&G.viewW, viewW);
    atomic_store(&G.seed, seed);

    if (nWorkers <= 0) {
        long nc = sysconf(_SC_NPROCESSORS_ONLN);
        if (nc < 2) nc = 2;
        nWorkers = (int)nc - 1;
        if (nWorkers < 1) nWorkers = 1;
        if (nWorkers > 8) nWorkers = 8;
    }
    G.nWorkers = nWorkers;
    G.workers = calloc((size_t)nWorkers, sizeof *G.workers);
    if (!G.workers) { G.nWorkers = 0; return; }

    for (int i = 0; i < CHUNK_SLOTS; i++) {
        Slot *s = &g_slots[i];
        pthread_mutex_lock(&s->mx);
        free(s->data);
        s->data = NULL;
        atomic_store(&s->state, 0);
        atomic_store(&s->index, -1);
        pthread_mutex_unlock(&s->mx);
    }
    G.lowestAlive = 0;
    atomic_store(&G.stLowest, 0);
    atomic_store(&G.stHighest, -1);
    atomic_store(&G.stJobsDone, 0);
    atomic_store(&G.stJobsStale, 0);
    atomic_store(&G.stDummies, 0);
    atomic_store(&G.stEvicted, 0);
    atomic_store(&G.stRestarts, 0);
    atomic_store(&G.jobCount, 0);

    atomic_store(&G.running, 1);
    pthread_create(&G.managerTh, NULL, manager_main, NULL);
    for (int i = 0; i < nWorkers; i++)
        pthread_create(&G.workers[i], NULL, worker_main, NULL);
}

void TileManager_Stop(void)
{
    if (!atomic_load(&G.running)) return;
    atomic_store(&G.running, 0);
    pthread_mutex_lock(&G.cmdMx);
    pthread_cond_broadcast(&G.cmdCv);
    pthread_mutex_unlock(&G.cmdMx);
    pthread_mutex_lock(&G.jobMx);
    pthread_cond_broadcast(&G.jobCv);
    pthread_mutex_unlock(&G.jobMx);

    pthread_join(G.managerTh, NULL);
    for (int i = 0; i < G.nWorkers; i++)
        pthread_join(G.workers[i], NULL);
    free(G.workers);
    G.workers = NULL;
    G.nWorkers = 0;

    /* Restqueues leeren */
    pthread_mutex_lock(&G.cmdMx);
    while (G.cmdHead) { CmdNode *n = G.cmdHead; G.cmdHead = n->next; free(n); }
    G.cmdTail = NULL;
    pthread_mutex_unlock(&G.cmdMx);
    pthread_mutex_lock(&G.jobMx);
    while (G.jobHead) { JobNode *n = G.jobHead; G.jobHead = n->next; free(n); }
    G.jobTail = NULL;
    atomic_store(&G.jobCount, 0);
    pthread_mutex_unlock(&G.jobMx);

    for (int i = 0; i < CHUNK_SLOTS; i++) {
        Slot *s = &g_slots[i];
        pthread_mutex_lock(&s->mx);
        free(s->data);
        s->data = NULL;
        atomic_store(&s->state, 0);
        atomic_store(&s->index, -1);
        pthread_mutex_unlock(&s->mx);
    }
}

void TileManager_Request(int64_t camX)
{
    if (!atomic_load(&G.running)) return;
    push_cmd(CMD_REQUEST, camX, 0);
}

/* Fensterbreite (Weltpixel) zur Laufzeit ändern: die rechte
 * Generierungsgrenze (Lookahead) folgt sofort. Atomar -> thread-sicher;
 * der Manager liest G.viewW in jedem ensure_range(). */
void TileManager_SetViewW(int viewW)
{
    if (viewW > 0) atomic_store(&G.viewW, viewW);
}

void TileManager_Restart(uint64_t newSeed)
{
    if (!atomic_load(&G.running)) return;
    push_cmd(CMD_RESTART, 0, newSeed);
}

int TileManager_GetColumn(int64_t worldCol, int *height, int *spike,
                          int *deco, int *state)
{
    if (worldCol < 0) return 0;
    int64_t chunk = worldCol / CHUNK_COLS;
    int local = (int)(worldCol % CHUNK_COLS);
    Slot *s = &g_slots[chunk % CHUNK_SLOTS];
    pthread_mutex_lock(&s->mx);
    int ok = (atomic_load(&s->index) == chunk) && (atomic_load(&s->state) != 0);
    if (ok) {
        const ChunkData *cd = s->data;
        if (height) *height = cd->height[local];
        if (spike) *spike = (cd->spikeMask >> local) & 1;
        if (deco) *deco = cd->deco[local];
        if (state) *state = cd->state;
    }
    pthread_mutex_unlock(&s->mx);
    return ok;
}

int TileManager_CopyChunk(int64_t chunkIndex, ChunkData *out)
{
    Slot *s = &g_slots[chunkIndex % CHUNK_SLOTS];
    pthread_mutex_lock(&s->mx);
    int ok = (atomic_load(&s->index) == chunkIndex) && (atomic_load(&s->state) != 0);
    if (ok) *out = *s->data;
    pthread_mutex_unlock(&s->mx);
    return ok;
}

void TileManager_Stats(TileStats *out)
{
    if (!out) return;
    out->seed = atomic_load(&G.seed);
    out->workers = G.nWorkers;
    out->aliveSlots = 0;
    out->queuedJobs = atomic_load(&G.jobCount);
    out->jobsDone = atomic_load(&G.stJobsDone);
    out->jobsStale = atomic_load(&G.stJobsStale);
    out->dummiesMade = atomic_load(&G.stDummies);
    out->evicted = atomic_load(&G.stEvicted);
    out->restarts = atomic_load(&G.stRestarts);
    out->lowestChunk = atomic_load(&G.stLowest);
    out->highestChunk = atomic_load(&G.stHighest);
    for (int i = 0; i < CHUNK_SLOTS; i++)
        if (atomic_load(&g_slots[i].state) != 0) out->aliveSlots++;
}
#ifndef TILES_H
#define TILES_H

#include <stdint.h>

/* ---------------------------------------------------------------------------
 * IdleRunner - prozedurales, endlos scrollendes Tile-Weltsystem
 *
 * threadscape-Modell (Details siehe README.md):
 *
 *   Hauptthread (Spiel)         Verwaltungs-Thread (Manager)      Worker-Pool (N Threads)
 *   ----------------------      ------------------------------     ------------------------
 *   TileManager_Request(camX)-> Befehlsqueue (Mutex+Condvar)
 *                                - legt DUMMY-Tile an (sofort, billig)
 *                                - verwirft Tiles links (Eviction)
 *                                - schiebt echten Auftrag -------> Jobqueue -> generiert ->
 *                                                                  publisht unter Slot-Mutex
 *
 * Thread-Sicherheit (Invarianten):
 *   - Chunk-Inhalte entstehen als REINE Funktion (seed, chunkIndex) in einem
 *     Worker -> waehrend der Generierung gibt es keine gemeinsamen mutable
 *     Zustaende.
 *   - Oeffentlich-Machen (publish), Ersetzen und Verwerfen (Eviction) laufen
 *     ausschliesslich unter dem Mutex des jeweiligen Slots.
 *   - Kein Thread haelt jemals zwei Slot-Mutexe gleichzeitig -> kein Deadlock.
 *   - Generations-Zaehler invalidieren alte Auftraege (Restart/Eviction); Worker
 *     verwerfen stale Jobs statt falscher Daten zu veröffentlichen.
 *   - Publishte ChunkData sind IMMUTABLE (ausser state-Feld zur Info);
 *     mutable Spiel-Zustand (z.B. eingesammelte Muenzen) lebt nur im
 *     Hauptthread (siehe game.c).
 * --------------------------------------------------------------------------- */

#define TILE_PX        32                 /* Kantenlaenge eines Welt-Tiles (Pixel) */
#define CHUNK_COLS     16                 /* Spalten pro Chunk                    */
#define CHUNK_PX_W     (CHUNK_COLS * TILE_PX) /* Chunk-Breite in Pixeln (512)     */
#define CHUNK_SLOTS    32                 /* Slot-Tabelle (Zweierpotenz!)         */
#define WORLD_ROWS      23                 /* Welt-Hoehe in Tiles (736 px)        */
#define COINS_PER_CHUNK 20
#define PLATS_PER_CHUNK 6

/* Chunk-Semantik-Daten. Nach dem Publish ist alles bis auf `state` (Infofeld)
 * IMMUTABLE. Mutable Spiel-Zustand (Muenzen eingesammelt) liegt ausserhalb,
 * im Hauptthread (siehe game.c). */
typedef struct {
    int64_t  index;                       /* Chunk-Index = Weltspalte / CHUNK_COLS */
    uint64_t seed;                          /* Welt-Seed dieses Chunks             */
    uint64_t gen;                             /* Generation bei Erzeugung           */
    int      state;                           /* 1 = Dummy, 2 = echt              */

    int16_t  height[CHUNK_COLS];              /* Bodenhoehe in Tiles (0 = Graben) */
    uint8_t  deco[CHUNK_COLS];                 /* Deko-Typ pro Spalte (0 = keine)   */
    uint16_t spikeMask;                        /* Bit c: Stacheln auf Spalte c     */

    int16_t  coinCol[COINS_PER_CHUNK];         /* Muenzen: Spalte (chunk-lokal)     */
    int16_t  coinRow[COINS_PER_CHUNK];         /*          Row (Tiles ab Weltboden) */
    int      nCoins;

    int16_t  platCol[PLATS_PER_CHUNK];         /* Plattformen: Startspalte (lokal)  */
    int16_t  platLen[PLATS_PER_CHUNK];          /*          Laenge in Tiles          */
    int16_t  platRow[PLATS_PER_CHUNK];          /*          Oberkante (Row ab Weltboden) */
    int      nPlats;
} ChunkData;

/* Snapshot der System-Zaehler fuer HUD/Debug */
typedef struct {
    uint64_t seed;
    int      workers;
    int      aliveSlots;          /* Currently occupied slots (dummy or real) */
    int      queuedJobs;          /* Jobs currently in the queue             */
    uint64_t jobsDone;            /* chunks real generated overall           */
    uint64_t jobsStale;           /* discarded due to generation mismatch    */
    uint64_t dummiesMade;         /* dummy tiles created by manager          */
    uint64_t evicted;             /* chunks thrown away (left scroll)        */
    uint64_t restarts;            /* world restarts                          */
    int64_t  lowestChunk;         /* manager: lowest chunk still alive       */
    int64_t  highestChunk;        /* manager: highest chunk generated        */
} TileStats;

/* Startet Verwaltungs-Thread + Worker-Pool. nWorkers <= 0 -> automatisch
 * (Anzahl Kerne - 1, begrenzt auf 1..8). viewW =Spielfeld-Breite in Pixeln
 * (fuer den Lookahead des Managers; 0 -> 1280). */
void TileManager_Start(int nWorkers, uint64_t seed, int viewW);
void TileManager_Stop(void);

/* Hauptthread -> Verwaltungs-Thread: "Sorge fuer Tiles im Bereich um camX
 * (Kamera-X in Weltpixeln, >= 0)" anfragen. Non-blockierend (Queue-Push). */
void TileManager_Request(int64_t camX);

/* Hauptthread -> Verwaltungs-Thread: sichtbare Fensterbreite (in Weltpixeln)
 * AENDERN. Der Manager nutzt viewW als rechte Generierungsgrenze (Lookahead).
 * Atomar gespeichert; der Manager liest den Wert in jedem ensure_range().
 * So folgt die Generierung live jeder Fensterbreiten-Änderung — kein
 * "nicht generierter Bereich" mehr bei sehr breiten Fenstern. */
void TileManager_SetViewW(int viewW);

/* Hauptthread -> Verwaltungs-Thread: neues Welt-Seed; alle Slots werden
 * geleert (Generationen invalidieren laufende Auftraege). */
void TileManager_Restart(uint64_t newSeed);

/* Liest eine einzige Weltspalte. Ruegabe: 1 bei Erfolg, 0 wenn der Chunk
 * (noch) nicht existiert (Aufrufer nutzt dann Fallback). */
int  TileManager_GetColumn(int64_t worldCol, int *height, int *spike, int *deco, int *state);

/* Kopiert die Semantik-Daten eines Chunks unter Slot-Mutex. Ruegabe: 1 wenn
 * kopiert (out->state = 1 dummy / 2 echt), 0 wenn nicht vorhanden. */
int  TileManager_CopyChunk(int64_t chunkIndex, ChunkData *out);

void TileManager_Stats(TileStats *out);

#endif /* TILES_H */
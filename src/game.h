#ifndef GAME_H
#define GAME_H

#include <stdint.h>

/* IdleRunner - Hauptspielschleife. Wird von main.c nach SDL_Wrapper_Init()
 * aufgerufen. Alle Zeichen-/Eingabe-Funktionen kommen aus sdl_wrapper.h. */

typedef struct {
    int workers;        /* Tile-Worker-Threads (<=0 = automatisch)          */
    int fps;            /* Frame-Limit (0 = unbegrenzt)                     */
    int software;       /* 1 = Software-Rendering-Pipeline                  */
    uint64_t seed;      /* Welt-Seed (0 = zufällig)                         */
    const char *shots;  /* Verzeichnis für Screenshots oder NULL              */
    double maxSec;      /* nach N Sekunden beenden (<0 = endlos)              */
    int ai;             /* 1 = Self-Playing-KI, 0 = nur Welt (Test)          */
    int debug;          /* 1 = Debug-Overlay sofort aktiv                     */
} GameConfig;

void GameMain(const GameConfig *cfg);

#endif /* GAME_H */
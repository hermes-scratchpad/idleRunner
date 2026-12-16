/* IdleRunner - Einstiegspunkt.
 *
 * Gleiche Konvention wie die Beispiel-main.c des sdl_wrapper:
 *   --software                    -> Software-Rendering-Pipeline erzwingen
 *   FORCE_SOFTWARE_RENDERING=1    -> dito ueber Umgebungsvariable
 *
 * Zusaetzliche Projekt-Optionen:
 *   --workers N    Tile-Worker-Threads (0 = automatisch: Kerne-1, max 8)
 *   --seed N       Welt-Seed (0 = zufällig)
 *   --fps N         Frame-Limit (0 = unbegrenzt)
 *   --shots DIR    speichere alle 5s einen BMP-Screenshot nach DIR
 *   --maxsec N     nach N Sekunden automatisch beenden ( fuer Tests )
 *   --w N --h N    Fenstergröße (default 1280x720)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdl_wrapper.h"
#include "game.h"

int main(int argc, char **argv)
{
    int software = 0;
    int workers = 0;
    int fps = 60;
    int winW = 1280, winH = 720;
    uint64_t seed = 0;
    const char *shots = NULL;
    double maxsec = -1;
    int noai = 0, debug = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--software")) software = 1;
        else if (!strcmp(argv[i], "--workers") && i + 1 < argc) workers = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc) seed = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--fps") && i + 1 < argc) fps = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--shots") && i + 1 < argc) shots = argv[++i];
        else if (!strcmp(argv[i], "--maxsec") && i + 1 < argc) maxsec = atof(argv[++i]);
        else if (!strcmp(argv[i], "--noai")) noai = 1;
        else if (!strcmp(argv[i], "--debug")) debug = 1;
        else if (!strcmp(argv[i], "--w") && i + 1 < argc) winW = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--h") && i + 1 < argc) winH = atoi(argv[++i]);
        else {
            fprintf(stderr, "Unbekannte Option: %s\n", argv[i]);
            return 1;
        }
    }

    const char *envSw = getenv("FORCE_SOFTWARE_RENDERING");
    if (envSw && !strcmp(envSw, "1")) software = 1;
    const char *envShots = getenv("IDLE_RUNNER_SHOTS");
    if (envShots && !shots) shots = envShots;
    const char *envMax = getenv("IDLE_RUNNER_MAXSEC");
    if (envMax && maxsec < 0) maxsec = atof(envMax);
    /* Headless (kein X-Display): Software-Pipeline ist der sichere Weg */
    if (!getenv("DISPLAY") && !software) software = 1;

    if (SDL_Wrapper_Init(winW, winH, "IdleRunner", software) != 0) {
        fprintf(stderr, "Fehler: SDL konnte nicht initialisiert werden.\n");
        return 1;
    }

    GameConfig cfg;
    cfg.workers = workers;
    cfg.fps = fps;
    cfg.software = software;
    cfg.seed = seed;
    cfg.shots = shots;
    cfg.maxSec = maxsec;
    cfg.ai = noai ? 0 : 1;
    cfg.debug = debug;

    GameMain(&cfg);
    SDL_Wrapper_Quit();
    return 0;
}
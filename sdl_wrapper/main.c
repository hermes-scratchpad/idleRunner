#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#ifdef __ANDROID__
#include <SDL.h>   /* definiert main() zu SDL_main() um (Einstiegspunkt der Android-App) */
#endif

#include "sdl_wrapper.h"
#include "game.h"

#define WINDOW_WIDTH  1280
#define WINDOW_HEIGHT 720
#define WINDOW_TITLE  "<unnamed>"

int main(int argc, char **argv)
{
    int software = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--software")) software = 1;
    }

    int winW = 1280;
    int winH =  720;

    const char *envSw = getenv("FORCE_SOFTWARE_RENDERING");
    if (envSw && !strcmp(envSw, "1")) software = 1;
    if (SDL_Wrapper_Init(winW, winH, WINDOW_TITLE, software) != 0) {
        fprintf(stderr, "Fehler: SDL konnte nicht initialisiert werden.\n");
        return 1;
    }

    GameMain();

    SDL_Wrapper_Quit();

    return 0;
}

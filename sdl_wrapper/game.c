#include "game.h"
#include "sdl_wrapper.h"

static void HandleKey(int key, int *quit) {
    if (key == 0) return;
    if (key == 27) {                          /* ESC: beenden */
        *quit = 1;
        return;
    }
}

void GameMain(void) {
    
    int quit=0;

    while (!ShouldQuit() && !quit) {
        int key = GetKey();
        HandleKey(key, &quit);
        DrawOutput(0);
        
        // -------------------------------------
        
        FlipBuffers();
    }
}

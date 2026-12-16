#ifndef SDL_WRAPPER_SW_H
#define SDL_WRAPPER_SW_H

/* Software-Renderer für den SDL-Wrapper (ohne SDL_Renderer / GPU).
 *
 * Wird von sdl_wrapper.c nur benutzt, wenn SDL_Wrapper_Init(..., software=1) aufgerufen wird
 * oder die Hardware-Initialisierung fehlschlägt. Alle Funktionen entsprechen 1:1 den
 * gleichnamigen öffentlichen Funktionen aus sdl_wrapper.h (Präfix SW_).
 *
 * Alle Pixel liegen als uint32 0xAARRGGBB vor (native Reihenfolge von X11 und SDL-Fensteroberflächen),
 * gezeichnet wird mit Nearest-Neighbor und Ganzzahl-Arithmetik. Fenster: entweder eine SDL-Fensteroberfläche
 * (SDL_GetWindowSurface) oder - wenn SDL gar nicht initialisiert werden kann - direkt X11 (libX11 wird zur
 * Laufzeit geladen, es wird nichts dazugelinkt). */

/* sdlWindow: SDL_Window* (void* um SDL.h hier nicht zu brauchen) oder NULL = direkt X11.
 * Rückgabe 0 = ok. usingX11 (optional) wird 1, wenn X11 direkt benutzt wird. */
int  SW_Init(void *sdlWindow, int width, int height, const char *title);
int  SW_UsesX11(void);
/* Streifen-Threads: 0 = aus (Sofort-Modus), -1 = halbe Anzahl der System-Threads, n > 0 = feste Anzahl
 * (auch 1 = ein Arbeits-Thread). Vor SW_Init() aufrufen; PANOPTYCUS_SW_THREADS überschreibt den Wert. */
void SW_SetThreads(int n);
int  SW_Threads(void);     /* tatsächlich laufende Arbeits-Threads */
void SW_Quit(void);

int  SW_LoadImage(const char *file);
int  SW_LoadImageGpu(const char *file);
int  SW_CreateImage(int w, int h);
int  SW_CreateImageFromPixels(int w, int h, const void *rgba);
int  SW_CreateStreamingImage(int w, int h);
void SW_UpdateImagePixels(int id, const void *rgba);
void SW_DestroyImage(int id);

void SW_DrawOutput(int id);
void SW_DrawImage(int id, int x, int y, int w, int h);
void SW_DrawImageTint(int id, int x, int y, int w, int h, int c);
void SW_DrawImagePartTint(int id, int sx, int sy, int sw, int sh, int dx, int dy, int dw, int dh, int c);
void SW_DrawImageRotatedTint(int id, int x, int y, double angleDeg, double scale, int c);
void SW_DrawImageScreen(int id, double cx, double cy, double w, double h, double angleDeg, int c);
void SW_FillRect(int x, int y, int w, int h, int c);
void SW_DrawLine(int x1, int y1, int x2, int y2, int c);
void SW_Plot(int x, int y, int c);
int  SW_Point(int x, int y);
void SW_SetClipRect(int x, int y, int w, int h);
void SW_ClearClipRect(void);

int            *SW_GetImagePixels(int id, int *outW, int *outH);
unsigned char  *SW_GetImageGreenChannel(int id, int *outW, int *outH);
int             SW_SaveScreenshot(const char *file);

/* Fenstergröße (Zeichenfläche des aktuellen Ziels, wie SDL_GetRendererOutputSize) */
void SW_WindowSize(int *w, int *h);
void SW_SetFullscreen(int on);

/* Bild auf den Bildschirm bringen */
void SW_Present(void);

/* Nur X11-Direktbetrieb: Ereignisse abarbeiten (füttert die SWI_*-Funktionen) und Zeigerzustand */
void SW_PumpEvents(void);
int  SW_PointerX(void);      /* -1 = Zeiger nicht im Fenster */
int  SW_PointerY(void);
int  SW_KeyF1Held(void);

/* Eingabe-Einspeisung: in sdl_wrapper.c definiert, vom X11-Teil aufgerufen */
void SWI_Button(int index /*0 links,1 rechts,2 mitte*/, int down);
void SWI_Key(int key);
void SWI_Wheel(int delta);
void SWI_Quit(void);

#endif

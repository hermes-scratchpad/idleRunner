#include "sdl_wrapper.h"
#include "sdl_wrapper_sw.h"

#include <SDL.h>
#include <SDL_image.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ---------------------------------------------------------------- */
/* interner Zustand                                                  */
/* ---------------------------------------------------------------- */

typedef struct {
    SDL_Texture *tex;
    SDL_Surface *surface; /* NULL bei CreateImage()-Bildern (reine Render-Ziele);
                              bei LoadImage() die CPU-Kopie für schnelles Bulk-Lesen. */
    int w, h;
} Image;

static SDL_Window   *window   = NULL;
static SDL_Renderer *renderer = NULL;
static int gSw = 0;      /* 1: Software-Renderer (sdl_wrapper_sw.c) statt SDL_Renderer */
static int gX11 = 0;     /* 1: Fenster/Eingabe direkt über X11 (SDL gar nicht benutzbar) */

static Image *images    = NULL;   /* images[0] entspricht Bild-ID 1 */
static int    imageCount = 0;
static int    imageCapacity = 0;

static int quitFlag    = 0;

/* Maustasten-Zustand, getrennt pro Taste. Index: 0=links, 1=rechts,
 * 2=mittig (Scrollrad). buttonIsDown ist der fortlaufende
 * "gehalten"-Zustand, die beiden Flags werden bei jedem
 * FlipBuffers() zurückgesetzt. */
static int buttonIsDown[3]       = { 0, 0, 0 };
static int buttonPressedFlag[3]  = { 0, 0, 0 };
static int buttonReleasedFlag[3] = { 0, 0, 0 };

static int firstKey    = 0;
static int wheelDelta  = 0;   /* Mausrad seit dem letzten FlipBuffers() */
static int textInputOn = 0;

/* ---- Touch: ein Finger = linke Maustaste, zwei Finger = Zoom/Verschieben-Geste ---- */
enum { TOUCH_NONE, TOUCH_SINGLE, TOUCH_GESTURE, TOUCH_CONSUMED };
#define TOUCH_PRESS_DELAY 0.07   /* s: so lange wartet ein Fingerdruck, ob ein zweiter Finger dazukommt */
static int         touchMode = TOUCH_NONE;
static int         usingTouch = 0;      /* 1: Zeigerposition kommt vom Finger statt von der Maus */
static SDL_FingerID fid[2];
static double      fx[2], fy[2];        /* Fingerpositionen in Fensterpixeln */
static double      ptrX = -1, ptrY = -1;
static int         ptrLinger = 0;       /* Position noch einen Frame nach dem Loslassen gültig (für den Klick) */
static int         pressPending = 0;    /* Druck erkannt, aber noch nicht an das Spiel gemeldet */
static double      pressTime = 0;
static int         gestureActive = 0;
static double      g0x, g0y, g0d;       /* Geste zu Beginn des Frames */
static double      g1x, g1y, g1d;       /* Geste aktuell */

/* ---------------------------------------------------------------- */
/* Hilfsfunktionen                                                   */
/* ---------------------------------------------------------------- */

static int SDLCALL AppEventWatch(void *userdata, SDL_Event *e);

static int StoreImage(SDL_Texture *tex, SDL_Surface *surface)
{
    if (!tex) return 0;

    /* freigegebene Plätze (DestroyImage) wiederverwenden */
    for (int i = 0; i < imageCount; i++) {
        if (images[i].tex == NULL && images[i].surface == NULL) {
            int w0 = 0, h0 = 0;
            SDL_QueryTexture(tex, NULL, NULL, &w0, &h0);
            SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
            images[i].tex = tex; images[i].surface = surface; images[i].w = w0; images[i].h = h0;
            return i + 1;
        }
    }
    if (imageCount >= imageCapacity) {
        int newCapacity = (imageCapacity == 0) ? 8 : imageCapacity * 2;
        Image *newArr = realloc(images, (size_t)newCapacity * sizeof(Image));
        if (!newArr) {
            SDL_DestroyTexture(tex);
            if (surface) SDL_FreeSurface(surface);
            return 0;
        }
        images = newArr;
        imageCapacity = newCapacity;
    }

    int w = 0, h = 0;
    SDL_QueryTexture(tex, NULL, NULL, &w, &h);
    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);

    images[imageCount].tex     = tex;
    images[imageCount].surface = surface;
    images[imageCount].w       = w;
    images[imageCount].h       = h;
    imageCount++;

    return imageCount; /* IDs beginnen bei 1 */
}

static SDL_Texture *GetTexture(int imageID)
{
    if (imageID <= 0 || imageID > imageCount) return NULL;
    return images[imageID - 1].tex;
}

/* liefert die aktuelle Größe der Zeichenfläche (in Pixeln); wird live
 * abgefragt, damit sie bei Größenänderungen immer aktuell ist. */
static void GetCurrentWindowSize(int *w, int *h)
{
    if (gSw) { SW_WindowSize(w, h); return; }
    SDL_GetRendererOutputSize(renderer, w, h);
}

/* ---------------------------------------------------------------- */
/* Initialisierung / Beendigung                                      */
/* ---------------------------------------------------------------- */

static void InitInputState(void)
{
    quitFlag = 0;
    for (int i = 0; i < 3; i++) {
        buttonIsDown[i]       = 0;
        buttonPressedFlag[i]  = 0;
        buttonReleasedFlag[i] = 0;
    }
    firstKey = 0;
}

/* Hinweise, Fenster und Ereignisse - für Hardware- und Software-Pfad gleich. renderer: 1 = SDL_Renderer anlegen */
static int InitSdl(int width, int height, const char *title, int withRenderer)
{
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        return 1;
    }

    int imgFlags = IMG_INIT_PNG | IMG_INIT_JPG;
    if ((IMG_Init(imgFlags) & imgFlags) == 0) {
        /* SDL_image konnte nicht vollständig initialisiert werden;
         * wir machen trotzdem weiter, LoadImage() kann dann für
         * manche Formate fehlschlagen. */
    }

    /* Finger werden hier selbst ausgewertet (Klick + Zwei-Finger-Geste);
     * SDL soll daraus keine zusätzlichen Mausereignisse machen. */
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");

#ifdef __ANDROID__
    Uint32 winFlags = SDL_WINDOW_SHOWN | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_RESIZABLE;
#else
    Uint32 winFlags = SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE;
#endif
    window = SDL_CreateWindow(title,
                               SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                               width, height, winFlags);
    if (!window) {
        IMG_Quit();
        SDL_Quit();
        return 1;
    }

    if (withRenderer) {
        SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");   /* weiche Skalierung */
        if (getenv("PANOPTYCUS_SOFTWARE"))   /* z.B. für Tests ohne GPU/Display */
            renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
        else
            renderer = SDL_CreateRenderer(window, -1,
                                           SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
        if (!renderer) {
            SDL_DestroyWindow(window);
            window = NULL;
            IMG_Quit();
            SDL_Quit();
            return 1;
        }
        SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
    } else if (SW_Init(window, width, height, title) != 0) {
        SDL_DestroyWindow(window);
        window = NULL;
        IMG_Quit();
        SDL_Quit();
        return 1;
    }
    SDL_AddEventWatch(AppEventWatch, NULL);

    /* Bildschirmtastatur/Texteingabe nur bei Bedarf (SetTextInput) - sonst würde
     * unter Android dauerhaft die Tastatur eingeblendet. */
#ifndef __ANDROID__
    SDL_StartTextInput();
    textInputOn = 1;
#else
    SDL_StopTextInput();
    textInputOn = 0;
#endif
    return 0;
}

/* software: 1 = Software-Renderer erzwingen. Schlägt die normale (Hardware-)Initialisierung fehl,
 * wird automatisch auf den Software-Renderer ausgewichen; geht auch SDL nicht, wird X11 direkt benutzt. */
int SDL_Wrapper_Init(int width, int height, const char *title, int software)
{
    gSw = 0; gX11 = 0;
    if (!software) {
        if (InitSdl(width, height, title, 1) == 0) { InitInputState(); return 0; }
        fprintf(stderr, "Hinweis: SDL-Renderer nicht verfuegbar - wechsle zum Software-Renderer.\n");
    }
    if (InitSdl(width, height, title, 0) == 0) {
        gSw = 1;
        InitInputState();
        return 0;
    }
    /* SDL (Fenster) nicht benutzbar: direkt X11. Bilder laden geht weiter über SDL_image. */
    int imgFlags = IMG_INIT_PNG | IMG_INIT_JPG;
    IMG_Init(imgFlags);
    if (SW_Init(NULL, width, height, title) == 0) {
        fprintf(stderr, "Hinweis: SDL-Fenster nicht verfuegbar - Ausgabe direkt ueber X11.\n");
        gSw = 1; gX11 = 1;
        InitInputState();
        return 0;
    }
    IMG_Quit();
    return 1;
}

void SDL_Wrapper_SetSoftwareThreads(int n) { SW_SetThreads(n); }

/* Eingabe-Einspeisung vom X11-Teil des Software-Renderers */
void SWI_Button(int idx, int down)
{
    if (idx < 0 || idx > 2) return;
    if (down) { if (!buttonIsDown[idx]) buttonPressedFlag[idx] = 1; buttonIsDown[idx] = 1; }
    else      { if (buttonIsDown[idx]) buttonReleasedFlag[idx] = 1; buttonIsDown[idx] = 0; }
}
void SWI_Key(int key)   { if (firstKey == 0) firstKey = key; }
void SWI_Wheel(int d)   { wheelDelta += d; }
void SWI_Quit(void)     { quitFlag = 1; }

void SDL_Wrapper_Quit(void)
{
    if (gSw) {
        SW_Quit();
        gSw = 0; gX11 = 0;
        if (window) { SDL_DestroyWindow(window); window = NULL; }
        IMG_Quit();
        if (SDL_WasInit(SDL_INIT_VIDEO)) SDL_Quit();
        return;
    }
    for (int i = 0; i < imageCount; i++) {
        if (images[i].tex) SDL_DestroyTexture(images[i].tex);
        if (images[i].surface) SDL_FreeSurface(images[i].surface);
    }
    free(images);
    images = NULL;
    imageCount = 0;
    imageCapacity = 0;

    if (renderer) { SDL_DestroyRenderer(renderer); renderer = NULL; }
    if (window)   { SDL_DestroyWindow(window);     window   = NULL; }

    IMG_Quit();
    SDL_Quit();
}

/* ---------------------------------------------------------------- */
/* Bilder                                                             */
/* ---------------------------------------------------------------- */

int LoadImage(const char *file)
{
    if (gSw) return SW_LoadImage(file);
    /* Als Surface laden (statt direkt als Textur), damit wir die
     * Pixel danach auch ohne GPU-Readback im RAM zur Verfügung haben
     * (siehe GetImagePixels()/GetImageGreenChannel()). */
    SDL_Surface *loaded = IMG_Load(file);
    if (!loaded) return 0;

    /* Auf ein festes Format bringen, damit wir beim Auslesen genau
     * wissen, wie die Bytes im Speicher liegen (R,G,B,A pro Pixel). */
    SDL_Surface *surface = SDL_ConvertSurfaceFormat(loaded, SDL_PIXELFORMAT_RGBA32, 0);
    SDL_FreeSurface(loaded);
    if (!surface) return 0;

    SDL_Texture *tex = SDL_CreateTextureFromSurface(renderer, surface);
    if (!tex) {
        SDL_FreeSurface(surface);
        return 0;
    }

    return StoreImage(tex, surface);
}

/* Nur für sehr große Bilder (Karten): wird nur als Textur gehalten, keine CPU-Kopie
 * (spart bei 8192x8192 px 256 MB RAM). Unterstützt die Grafikkarte/der Treiber keine
 * so große Textur (GL_MAX_TEXTURE_SIZE), wird das Bild schrittweise halbiert; beim
 * Zeichnen wird es ohnehin auf die gewünschte Größe gestreckt. */
int LoadImageGpu(const char *file)
{
    if (gSw) return SW_LoadImageGpu(file);
    SDL_Surface *loaded = IMG_Load(file);
    if (!loaded) return 0;

    SDL_Surface *cur = loaded;
    SDL_Texture *tex = SDL_CreateTextureFromSurface(renderer, cur);
    for (int tries = 0; !tex && tries < 3; tries++) {
        SDL_Surface *half = SDL_CreateRGBSurfaceWithFormat(0, cur->w / 2, cur->h / 2, 32, SDL_PIXELFORMAT_RGBA32);
        if (!half) break;
        SDL_SetSurfaceBlendMode(cur, SDL_BLENDMODE_NONE);
        SDL_BlitScaled(cur, NULL, half, NULL);
        if (cur != loaded) SDL_FreeSurface(cur);
        cur = half;
        tex = SDL_CreateTextureFromSurface(renderer, cur);
    }
    if (cur != loaded) SDL_FreeSurface(cur);
    SDL_FreeSurface(loaded);
    if (!tex) return 0;
    return StoreImage(tex, NULL);
}

/* Liest nur den Grün-Kanal eines Bildes (Kollisionskarte) ohne Textur und ohne
 * dauerhafte CPU-Kopie. Ergebnis mit free() freigeben. NULL bei Fehler. */
unsigned char *LoadImageGreen(const char *file, int *outWidth, int *outHeight)
{
    SDL_Surface *loaded = IMG_Load(file);
    if (!loaded) return NULL;
    SDL_Surface *surf = loaded;
    if (loaded->format->format != SDL_PIXELFORMAT_RGBA32) {
        surf = SDL_ConvertSurfaceFormat(loaded, SDL_PIXELFORMAT_RGBA32, 0);
        SDL_FreeSurface(loaded);
        if (!surf) return NULL;
    }
    int w = surf->w, h = surf->h;
    unsigned char *result = malloc((size_t)w * (size_t)h);
    if (result) {
        SDL_LockSurface(surf);
        const Uint8 *pixels = (const Uint8 *)surf->pixels;
        for (int y = 0; y < h; y++) {
            const Uint8 *row = pixels + (size_t)y * surf->pitch;
            for (int x = 0; x < w; x++) result[(size_t)y * w + x] = row[x * 4 + 1];
        }
        SDL_UnlockSurface(surf);
        if (outWidth)  *outWidth  = w;
        if (outHeight) *outHeight = h;
    }
    SDL_FreeSurface(surf);
    return result;
}

int CreateImage(int width, int height)
{
    if (gSw) return SW_CreateImage(width, height);
    if (width <= 0 || height <= 0) return 0;

    SDL_Texture *tex = SDL_CreateTexture(renderer,
                                          SDL_PIXELFORMAT_RGBA8888,
                                          SDL_TEXTUREACCESS_TARGET,
                                          width, height);
    if (!tex) return 0;

    /* neues Bild transparent leeren */
    SDL_Texture *prevTarget = SDL_GetRenderTarget(renderer);
    SDL_SetRenderTarget(renderer, tex);
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 0);
    SDL_RenderClear(renderer);
    SDL_SetRenderTarget(renderer, prevTarget);

    /* kein CPU-Puffer: CreateImage()-Bilder sind Render-Ziele und
     * ändern sich laufend - GetImagePixels() liefert dafür NULL. */
    return StoreImage(tex, NULL);
}

/* Statische Textur aus RGBA-Bytes (R,G,B,A je Pixel, Zeile für Zeile) */
int CreateImageFromPixels(int width, int height, const void *rgba)
{
    if (gSw) return SW_CreateImageFromPixels(width, height, rgba);
    if (width <= 0 || height <= 0 || !rgba) return 0;
    SDL_Texture *tex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, width, height);
    if (!tex) return 0;
    SDL_UpdateTexture(tex, NULL, rgba, width * 4);
    return StoreImage(tex, NULL);
}

/* Textur, deren Inhalt später mit UpdateImagePixels() ersetzt wird (z. B. Karten-Chunks) */
int CreateStreamingImage(int width, int height)
{
    if (gSw) return SW_CreateStreamingImage(width, height);
    if (width <= 0 || height <= 0) return 0;
    SDL_Texture *tex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, width, height);
    return StoreImage(tex, NULL);
}

void UpdateImagePixels(int imageID, const void *rgba)
{
    if (gSw) { SW_UpdateImagePixels(imageID, rgba); return; }
    SDL_Texture *tex = GetTexture(imageID);
    if (tex && rgba) SDL_UpdateTexture(tex, NULL, rgba, images[imageID - 1].w * 4);
}

/* Gibt die Textur frei; die ID wird später wiederverwendet. */
void DestroyImage(int imageID)
{
    if (gSw) { SW_DestroyImage(imageID); return; }
    if (imageID <= 0 || imageID > imageCount) return;
    Image *im = &images[imageID - 1];
    if (im->tex) SDL_DestroyTexture(im->tex);
    if (im->surface) SDL_FreeSurface(im->surface);
    im->tex = NULL; im->surface = NULL; im->w = im->h = 0;
}

/* ---------------------------------------------------------------- */
/* Zeichnen                                                           */
/* ---------------------------------------------------------------- */

void DrawOutput(int imageID)
{
    if (gSw) { SW_DrawOutput(imageID); return; }
    if (imageID == 0) {
        SDL_SetRenderTarget(renderer, NULL);
        return;
    }
    SDL_Texture *tex = GetTexture(imageID);
    if (tex) {
        SDL_SetRenderTarget(renderer, tex);
    }
}

void DrawImage(int imageID, int x, int y, int width, int height)
{
    if (gSw) { SW_DrawImage(imageID, x, y, width, height); return; }
    SDL_Texture *tex = GetTexture(imageID);
    if (!tex) return;

    SDL_Rect dst = { x, y, width, height };
    SDL_RenderCopy(renderer, tex, NULL, &dst);
}

void DrawImageRotated(int imageID, int x, int y, double angleDegree, double scale)
{
    if (gSw) { SW_DrawImageRotatedTint(imageID, x, y, angleDegree, scale, (int)0xFFFFFFFFu); return; }
    if (imageID <= 0 || imageID > imageCount) return;
    SDL_Texture *tex = images[imageID - 1].tex;
    if (!tex) return;

    /* Winkel auf den Bereich [0, 360) normalisieren, auch für
     * Werte weit außerhalb von 0-360 (positiv wie negativ). */
    double angle = fmod(angleDegree, 360.0);
    if (angle < 0.0) angle += 360.0;

    int srcW = images[imageID - 1].w;
    int srcH = images[imageID - 1].h;

    int dstW = (int)(srcW * scale);
    int dstH = (int)(srcH * scale);

    /* (x,y) ist der Mittelpunkt -> obere linke Ecke entsprechend
     * verschieben. Das Zentrum für die Rotation (center = NULL)
     * entspricht dann automatisch der Mitte dieses Rechtecks, also
     * genau (x,y). */
    SDL_Rect dst = { x - dstW / 2, y - dstH / 2, dstW, dstH };

    SDL_RenderCopyEx(renderer, tex, NULL, &dst, angle, NULL, SDL_FLIP_NONE);
}

void DrawImageRotatedOffset(int imageID, int x, int y, int x2, int y2,
                             double angleDegree, double scale)
{
    double rad  = angleDegree * M_PI / 180.0;
    double cosA = cos(rad);
    double sinA = sin(rad);

    /* (x2,y2) um denselben Winkel wie das Bild rotieren */
    double rotatedX = (double)x2 * cosA - (double)y2 * sinA;
    double rotatedY = (double)x2 * sinA + (double)y2 * cosA;

    int newX = x + (int)lround(rotatedX);
    int newY = y + (int)lround(rotatedY);

    DrawImageRotated(imageID, newX, newY, angleDegree, scale);
}

/* ---------------------------------------------------------------- */
/* Pixelzugriff                                                       */
/* ---------------------------------------------------------------- */

int RGB(int r, int g, int b)
{
    return RGBA(r, g, b, 255);
}

int RGBA(int r, int g, int b, int alpha)
{
    return ((r & 0xFF) << 24) | ((g & 0xFF) << 16) | ((b & 0xFF) << 8) | (alpha & 0xFF);
}

int Red(int c)
{
    return (c >> 24) & 0xFF;
}

int Green(int c)
{
    return (c >> 16) & 0xFF;
}

int Blue(int c)
{
    return (c >> 8) & 0xFF;
}

/* interner Helfer, analog zu Red()/Green()/Blue(), aber nicht Teil
 * der öffentlichen API, da nicht angefordert. */
static int ExtractAlpha(int c)
{
    return c & 0xFF;
}

void Plot(int x, int y, int c)
{
    if (gSw) { SW_Plot(x, y, c); return; }
    SDL_BlendMode prevMode;
    SDL_GetRenderDrawBlendMode(renderer, &prevMode);

    /* Farbe (inkl. Alpha) exakt schreiben statt zu verblenden, damit
     * Point() danach wieder denselben Wert liefert. */
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(renderer, (Uint8)Red(c), (Uint8)Green(c), (Uint8)Blue(c), (Uint8)ExtractAlpha(c));
    SDL_RenderDrawPoint(renderer, x, y);

    SDL_SetRenderDrawBlendMode(renderer, prevMode);
}

int Point(int x, int y)
{
    if (gSw) return SW_Point(x, y);
    Uint8 pixel[4] = { 0, 0, 0, 0 };
    SDL_Rect rect = { x, y, 1, 1 };

    /* SDL_PIXELFORMAT_RGBA32 liegt unabhängig von der Endianness der
     * Plattform immer als R,G,B,A im Speicher vor. */
    if (SDL_RenderReadPixels(renderer, &rect, SDL_PIXELFORMAT_RGBA32, pixel, 4) != 0) {
        return 0;
    }

    return RGBA(pixel[0], pixel[1], pixel[2], pixel[3]);
}

int *GetImagePixels(int imageID, int *outWidth, int *outHeight)
{
    if (gSw) return SW_GetImagePixels(imageID, outWidth, outHeight);
    if (imageID <= 0 || imageID > imageCount) return NULL;

    SDL_Surface *surf = images[imageID - 1].surface;
    if (!surf) return NULL; /* z.B. CreateImage()-Bild ohne CPU-Puffer */

    int w = surf->w;
    int h = surf->h;

    int *result = malloc((size_t)w * (size_t)h * sizeof(int));
    if (!result) return NULL;

    SDL_LockSurface(surf);
    const Uint8 *pixels = (const Uint8 *)surf->pixels;
    int pitch = surf->pitch;

    for (int y = 0; y < h; y++) {
        const Uint8 *row = pixels + (size_t)y * pitch;
        for (int x = 0; x < w; x++) {
            const Uint8 *p = row + x * 4; /* RGBA32 -> 4 Byte/Pixel */
            result[(size_t)y * w + x] = RGBA(p[0], p[1], p[2], p[3]);
        }
    }
    SDL_UnlockSurface(surf);

    if (outWidth)  *outWidth  = w;
    if (outHeight) *outHeight = h;
    return result;
}

unsigned char *GetImageGreenChannel(int imageID, int *outWidth, int *outHeight)
{
    if (gSw) return SW_GetImageGreenChannel(imageID, outWidth, outHeight);
    if (imageID <= 0 || imageID > imageCount) return NULL;

    SDL_Surface *surf = images[imageID - 1].surface;
    if (!surf) return NULL;

    int w = surf->w;
    int h = surf->h;

    unsigned char *result = malloc((size_t)w * (size_t)h);
    if (!result) return NULL;

    SDL_LockSurface(surf);
    const Uint8 *pixels = (const Uint8 *)surf->pixels;
    int pitch = surf->pitch;

    for (int y = 0; y < h; y++) {
        const Uint8 *row = pixels + (size_t)y * pitch;
        for (int x = 0; x < w; x++) {
            result[(size_t)y * w + x] = row[x * 4 + 1]; /* Grün-Kanal */
        }
    }
    SDL_UnlockSurface(surf);

    if (outWidth)  *outWidth  = w;
    if (outHeight) *outHeight = h;
    return result;
}

/* Wandelt SDL-Keycode + Modifier in den gewünschten ASCII-Wert um,
 * oder liefert 0, wenn die Taste ignoriert werden soll. */
static int TranslateKey(SDL_Keycode sym, Uint16 mod)
{
    if (sym == SDLK_RETURN || sym == SDLK_KP_ENTER) return 10;
    if (sym == SDLK_ESCAPE || sym == SDLK_AC_BACK) return 27;   /* Android-Zurück-Taste = Esc */
    if (sym == SDLK_BACKSPACE) return 8;
    if (sym == SDLK_TAB) return (mod & KMOD_SHIFT) ? 1001 : 9;
    if (sym == SDLK_UP) return 1002;
    if (sym == SDLK_DOWN) return 1003;
    if (sym == SDLK_LEFT) return 1004;
    if (sym == SDLK_RIGHT) return 1005;

    /* druckbare Zeichen kommen normalerweise über SDL_TEXTINPUT rein,
     * hier fangen wir nur die o.g. Sonderfälle ab. */
    return 0;
}

/* Wandelt einen SDL-Maustasten-Code in unseren internen Array-Index
 * (0=links, 1=rechts, 2=mitte) um, oder -1 für nicht unterstützte
 * Tasten (z.B. die zusätzlichen "X1"/"X2"-Maustasten). */
static int ButtonToIndex(Uint8 sdlButton)
{
    switch (sdlButton) {
        case SDL_BUTTON_LEFT:   return 0;
        case SDL_BUTTON_RIGHT:  return 1;
        case SDL_BUTTON_MIDDLE: return 2;
        default:                return -1;
    }
}

static int frameLimit = 0;
static Uint64 lastFrameTicks = 0;

double GetTimeSeconds(void) { return (double)SDL_GetPerformanceCounter() / (double)SDL_GetPerformanceFrequency(); }
void SetVSync(int on)   { if (!gSw && renderer) SDL_RenderSetVSync(renderer, on ? 1 : 0); }
void SetFullscreen(int on) {
#ifdef __ANDROID__
    (void)on;   /* unter Android immer Vollbild */
#else
    if (gSw) { SW_SetFullscreen(on); return; }
    if (window) SDL_SetWindowFullscreen(window, on ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
#endif
}
void SetFrameLimit(int fps) { frameLimit = fps > 0 ? fps : 0; }
void SetClipRect(int x, int y, int w, int h) { if (gSw) { SW_SetClipRect(x, y, w, h); return; } SDL_Rect r = { x, y, w < 0 ? 0 : w, h < 0 ? 0 : h }; if (renderer) SDL_RenderSetClipRect(renderer, &r); }
void ClearClipRect(void) { if (gSw) { SW_ClearClipRect(); return; } if (renderer) SDL_RenderSetClipRect(renderer, NULL); }

/* ---------------------------------------------------------------- */
/* Touch-Auswertung                                                  */
/* ---------------------------------------------------------------- */

static int fused[2] = { 0, 0 };

static int FingerSlot(SDL_FingerID id)
{
    for (int i = 0; i < 2; i++) if (fused[i] && fid[i] == id) return i;
    return -1;
}

static void GestureRefresh(void)
{
    g1x = (fx[0] + fx[1]) / 2.0;
    g1y = (fy[0] + fy[1]) / 2.0;
    g1d = hypot(fx[1] - fx[0], fy[1] - fy[0]);
}

/* meldet einen wartenden Fingerdruck als Druck der linken Maustaste */
static void FirePress(void)
{
    if (!pressPending) return;
    pressPending = 0;
    if (!buttonIsDown[0]) buttonPressedFlag[0] = 1;
    buttonIsDown[0] = 1;
}

static void HandleFinger(const SDL_Event *e)
{
    int w, h;
    GetCurrentWindowSize(&w, &h);
    /* Nur Touchscreens (direkt): Trackpads liefern ebenfalls Finger-Ereignisse (z.B. macOS),
     * dort bedient der Mauszeiger - die dürfen keine Klicks/Gesten auslösen. */
    SDL_TouchDeviceType tt = SDL_GetTouchDeviceType(e->tfinger.touchId);
    if (tt == SDL_TOUCH_DEVICE_INDIRECT_ABSOLUTE || tt == SDL_TOUCH_DEVICE_INDIRECT_RELATIVE) return;
    double x = e->tfinger.x * w, y = e->tfinger.y * h;
    int slot = FingerSlot(e->tfinger.fingerId);

    if (e->type == SDL_FINGERDOWN) {
        usingTouch = 1;
        if (slot >= 0) return;
        if (touchMode == TOUCH_NONE) {
            fused[0] = 1; fid[0] = e->tfinger.fingerId; fx[0] = x; fy[0] = y;
            ptrX = x; ptrY = y; ptrLinger = 0;
            touchMode = TOUCH_SINGLE;
            pressPending = 1; pressTime = GetTimeSeconds();
        } else if (touchMode == TOUCH_SINGLE) {
            fused[1] = 1; fid[1] = e->tfinger.fingerId; fx[1] = x; fy[1] = y;
            /* zweiter Finger: der erste war der Beginn einer Geste, kein Klick */
            if (pressPending) pressPending = 0;
            else if (buttonIsDown[0]) buttonIsDown[0] = 0;
            touchMode = TOUCH_GESTURE;
            gestureActive = 1;
            GestureRefresh();
            g0x = g1x; g0y = g1y; g0d = g1d;
        }
        /* weitere Finger werden ignoriert */
    } else if (e->type == SDL_FINGERMOTION) {
        if (slot < 0) return;
        fx[slot] = x; fy[slot] = y;
        if (touchMode == TOUCH_SINGLE && slot == 0) { ptrX = x; ptrY = y; }
        else if (touchMode == TOUCH_GESTURE) GestureRefresh();
    } else if (e->type == SDL_FINGERUP) {
        if (slot < 0) return;
        fused[slot] = 0;
        if (touchMode == TOUCH_SINGLE) {
            ptrX = x; ptrY = y;
            FirePress();                       /* kurzes Antippen = Klick (Druck + Loslassen) */
            if (buttonIsDown[0]) { buttonReleasedFlag[0] = 1; buttonIsDown[0] = 0; }
            ptrLinger = 1;
            touchMode = TOUCH_NONE;
        } else if (touchMode == TOUCH_GESTURE) {
            gestureActive = 0;
            touchMode = (fused[0] || fused[1]) ? TOUCH_CONSUMED : TOUCH_NONE;
        } else if (touchMode == TOUCH_CONSUMED) {
            if (!fused[0] && !fused[1]) touchMode = TOUCH_NONE;
        }
    }
}

/* Wird beim Wechsel der App in den Hintergrund aufgerufen (Android) - synchron, noch
 * bevor das Betriebssystem die App anhält. */
static void (*pauseCallback)(void) = NULL;
void SetPauseCallback(void (*cb)(void)) { pauseCallback = cb; }

static int SDLCALL AppEventWatch(void *userdata, SDL_Event *e)
{
    (void)userdata;
    if ((e->type == SDL_APP_WILLENTERBACKGROUND || e->type == SDL_APP_TERMINATING) && pauseCallback)
        pauseCallback();
    return 1;
}

int GetPinchGesture(double *ratio, double *c0x, double *c0y, double *c1x, double *c1y)
{
    if (!gestureActive) return 0;
    double r = (g0d > 4.0) ? g1d / g0d : 1.0;
    if (fabs(r - 1.0) < 1e-9 && g0x == g1x && g0y == g1y) return 0;
    if (ratio) *ratio = r;
    if (c0x) *c0x = g0x;
    if (c0y) *c0y = g0y;
    if (c1x) *c1x = g1x;
    if (c1y) *c1y = g1y;
    return 1;
}

void SetTextInput(int on)
{
#ifndef __ANDROID__
    (void)on;   /* Desktop: Texteingabe bleibt dauerhaft aktiv (wie bisher) */
    return;
#endif
    on = on != 0;
    if (on == textInputOn) return;
    textInputOn = on;
    if (on) SDL_StartTextInput(); else SDL_StopTextInput();
}

void FlipBuffers(void)
{
    if (gSw) SW_Present(); else SDL_RenderPresent(renderer);

    /* Bildratenbegrenzung */
    if (frameLimit > 0) {
        Uint64 freq = SDL_GetPerformanceFrequency();
        Uint64 target = freq / (Uint64)frameLimit;
        Uint64 now = SDL_GetPerformanceCounter();
        if (lastFrameTicks && now - lastFrameTicks < target) {
            double ms = (double)(target - (now - lastFrameTicks)) * 1000.0 / (double)freq;
            if (ms > 2.0) SDL_Delay((Uint32)(ms - 1.0));
            while (SDL_GetPerformanceCounter() - lastFrameTicks < target) { /* kurz aktiv warten */ }
        }
        lastFrameTicks = SDL_GetPerformanceCounter();
    } else lastFrameTicks = 0;

    /* Eingabezustand für den neuen Frame zurücksetzen (buttonIsDown
     * bleibt bestehen, da es den "gehalten"-Zustand fortlaufend
     * beschreibt und nicht pro Frame zurückgesetzt wird). */
    for (int i = 0; i < 3; i++) {
        buttonPressedFlag[i]  = 0;
        buttonReleasedFlag[i] = 0;
    }
    firstKey  = 0;
    wheelDelta = 0;
    ptrLinger = 0;
    if (gestureActive) { g0x = g1x; g0y = g1y; g0d = g1d; }   /* Delta gilt je Frame */

    if (gX11) SW_PumpEvents();
    SDL_Event event;
    while (!gX11 && SDL_PollEvent(&event)) {
        switch (event.type) {
            case SDL_QUIT:
                quitFlag = 1;
                break;

            case SDL_FINGERDOWN:
            case SDL_FINGERMOTION:
            case SDL_FINGERUP:
                HandleFinger(&event);
                break;

            case SDL_MOUSEMOTION:
                if (event.motion.which != SDL_TOUCH_MOUSEID) usingTouch = 0;
                break;

            case SDL_MOUSEBUTTONDOWN: {
                int idx = ButtonToIndex(event.button.button);
                if (event.button.which != SDL_TOUCH_MOUSEID) usingTouch = 0;
                if (idx >= 0) {
                    if (!buttonIsDown[idx]) buttonPressedFlag[idx] = 1;
                    buttonIsDown[idx] = 1;
                }
                break;
            }

            case SDL_MOUSEBUTTONUP: {
                int idx = ButtonToIndex(event.button.button);
                if (idx >= 0) {
                    if (buttonIsDown[idx]) buttonReleasedFlag[idx] = 1;
                    buttonIsDown[idx] = 0;
                }
                break;
            }

            case SDL_KEYDOWN: {
                if (firstKey == 0) {
                    int k = TranslateKey(event.key.keysym.sym, event.key.keysym.mod);
                    if (k != 0) firstKey = k;
                }
                break;
            }

            case SDL_MOUSEWHEEL:
                wheelDelta += event.wheel.y;
                break;

            case SDL_TEXTINPUT: {
                if (firstKey == 0) {
                    unsigned char c = (unsigned char)event.text.text[0];
                    if (c >= 32 && c < 127) {
                        firstKey = c;
                    }
                }
                break;
            }

            default:
                break;
        }
    }

    /* Fingerdruck, bei dem kein zweiter Finger dazukam, gilt jetzt als gedrückt
     * (gehaltener Finger = gehaltene Maustaste, z.B. zum Laufen). */
    if (pressPending && touchMode == TOUCH_SINGLE && GetTimeSeconds() - pressTime >= TOUCH_PRESS_DELAY)
        FirePress();
}

/* ---------------------------------------------------------------- */
/* Eingabe                                                            */
/* ---------------------------------------------------------------- */

int GetMouseX(void)
{
    if (gX11) return SW_PointerX();
    if (usingTouch) return (touchMode == TOUCH_SINGLE || ptrLinger) ? (int)ptrX : -1;
    if (SDL_GetMouseFocus() != window) return -1;

    int x, y, w, h;
    SDL_GetMouseState(&x, &y);
    GetCurrentWindowSize(&w, &h);
    if (x < 0 || y < 0 || x >= w || y >= h) return -1;
    return x;
}

int GetMouseY(void)
{
    if (gX11) return SW_PointerY();
    if (usingTouch) return (touchMode == TOUCH_SINGLE || ptrLinger) ? (int)ptrY : -1;
    if (SDL_GetMouseFocus() != window) return -1;

    int x, y, w, h;
    SDL_GetMouseState(&x, &y);
    GetCurrentWindowSize(&w, &h);
    if (x < 0 || y < 0 || x >= w || y >= h) return -1;
    return y;
}

int GetMousePressed(int button)
{
    if (button == 0) {
        return buttonPressedFlag[0] || buttonPressedFlag[1] || buttonPressedFlag[2];
    }
    if (button >= 1 && button <= 3) {
        return buttonPressedFlag[button - 1];
    }
    return 0; /* ungültiger button-Wert */
}

int GetMouseReleased(int button)
{
    if (button == 0) {
        return buttonReleasedFlag[0] || buttonReleasedFlag[1] || buttonReleasedFlag[2];
    }
    if (button >= 1 && button <= 3) {
        return buttonReleasedFlag[button - 1];
    }
    return 0;
}

int GetMouseIsPressed(int button)
{
    if (button == 0) {
        return buttonIsDown[0] || buttonIsDown[1] || buttonIsDown[2];
    }
    if (button >= 1 && button <= 3) {
        return buttonIsDown[button - 1];
    }
    return 0;
}

void ClearKey(void)
{
    firstKey = 0;
}

int GetKey(void)
{
    return firstKey;
}

/* ---------------------------------------------------------------- */
/* Fenstergröße                                                       */
/* ---------------------------------------------------------------- */

int WindowWidth(void)
{
    int w, h;
    GetCurrentWindowSize(&w, &h);
    return w;
}

int WindowHeight(void)
{
    int w, h;
    GetCurrentWindowSize(&w, &h);
    return h;
}

int ShouldQuit(void)
{
    return quitFlag;
}

/* ---------------------------------------------------------------- */
/* Erweiterungen (UI)                                                 */
/* ---------------------------------------------------------------- */

void FillRect(int x, int y, int w, int h, int c)
{
    if (gSw) { SW_FillRect(x, y, w, h, c); return; }
    if (w <= 0 || h <= 0) return;
    SDL_SetRenderDrawColor(renderer, (Uint8)Red(c), (Uint8)Green(c), (Uint8)Blue(c), (Uint8)(c & 0xFF));
    SDL_Rect r = { x, y, w, h };
    SDL_RenderFillRect(renderer, &r);
}

/* Screen-Blending: aus = 1 - (1 - alt) * (1 - neu) = neu + alt * (1 - neu). Die Textur ist eine Helligkeitskarte (schwarz = keine Wirkung);
 * die Farbe c (0xRRGGBBAA) wird mit dem Alpha multipliziert (Blenden/Überblenden), das Textur-Alpha wird nicht benutzt.
 * Fehlt dem Renderer der freie Mischmodus (z. B. Software), wird auf additiv zurückgegriffen. */
void DrawImageScreen(int imageID, double cx, double cy, double w, double h, double angleDegree, int c)
{
    if (gSw) { SW_DrawImageScreen(imageID, cx, cy, w, h, angleDegree, c); return; }
    SDL_Texture *tex = GetTexture(imageID);
    if (!tex) return;
    static SDL_BlendMode screenMode = SDL_BLENDMODE_INVALID;
    static int screenOk = -1;
    if (screenMode == SDL_BLENDMODE_INVALID)
        screenMode = SDL_ComposeCustomBlendMode(SDL_BLENDFACTOR_ONE, SDL_BLENDFACTOR_ONE_MINUS_SRC_COLOR, SDL_BLENDOPERATION_ADD,
                                                SDL_BLENDFACTOR_ZERO, SDL_BLENDFACTOR_ONE, SDL_BLENDOPERATION_ADD);
    if (screenOk != 0 && SDL_SetTextureBlendMode(tex, screenMode) != 0) {
        screenOk = 0;
        SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_ADD);
    } else if (screenOk != 0) screenOk = 1;
    if (screenOk == 0) SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_ADD);
    int a = c & 0xFF;
    SDL_SetTextureColorMod(tex, (Uint8)(Red(c) * a / 255), (Uint8)(Green(c) * a / 255), (Uint8)(Blue(c) * a / 255));
    SDL_SetTextureAlphaMod(tex, 255);
    SDL_Rect dst = { (int)floor(cx - w / 2), (int)floor(cy - h / 2), (int)ceil(w), (int)ceil(h) };
    SDL_RenderCopyEx(renderer, tex, NULL, &dst, fmod(angleDegree, 360.0), NULL, SDL_FLIP_NONE);
    SDL_SetTextureColorMod(tex, 255, 255, 255);
    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
}

int KeyHeldF1(void)
{
    if (gX11) return SW_KeyF1Held();
    const Uint8 *ks = SDL_GetKeyboardState(NULL);
    return ks && ks[SDL_SCANCODE_F1];
}

void DrawImageTint(int imageID, int x, int y, int width, int height, int c)
{
    if (gSw) { SW_DrawImageTint(imageID, x, y, width, height, c); return; }
    SDL_Texture *tex = GetTexture(imageID);
    if (!tex) return;
    SDL_SetTextureColorMod(tex, (Uint8)Red(c), (Uint8)Green(c), (Uint8)Blue(c));
    SDL_SetTextureAlphaMod(tex, (Uint8)(c & 0xFF));
    SDL_Rect dst = { x, y, width, height };
    SDL_RenderCopy(renderer, tex, NULL, &dst);
    SDL_SetTextureColorMod(tex, 255, 255, 255);
    SDL_SetTextureAlphaMod(tex, 255);
}

int GetMouseWheel(void)
{
    return wheelDelta;
}

int SaveScreenshot(const char *file)
{
    if (gSw) return SW_SaveScreenshot(file);
    int w, h;
    SDL_Texture *target = SDL_GetRenderTarget(renderer);
    if (target) SDL_QueryTexture(target, NULL, NULL, &w, &h);
    else SDL_GetRendererOutputSize(renderer, &w, &h);
    SDL_Surface *surf = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_ARGB8888);
    if (!surf) return 1;
    int rc = SDL_RenderReadPixels(renderer, NULL, SDL_PIXELFORMAT_ARGB8888, surf->pixels, surf->pitch);
    if (rc == 0) rc = SDL_SaveBMP(surf, file);
    SDL_FreeSurface(surf);
    return rc != 0;
}

void DrawImagePartTint(int imageID, int sx, int sy, int sw, int sh,
                       int dx, int dy, int dw, int dh, int c)
{
    if (gSw) { SW_DrawImagePartTint(imageID, sx, sy, sw, sh, dx, dy, dw, dh, c); return; }
    SDL_Texture *tex = GetTexture(imageID);
    if (!tex) return;
    SDL_SetTextureColorMod(tex, (Uint8)Red(c), (Uint8)Green(c), (Uint8)Blue(c));
    SDL_SetTextureAlphaMod(tex, (Uint8)(c & 0xFF));
    SDL_Rect src = { sx, sy, sw, sh };
    SDL_Rect dst = { dx, dy, dw, dh };
    SDL_RenderCopy(renderer, tex, &src, &dst);
    SDL_SetTextureColorMod(tex, 255, 255, 255);
    SDL_SetTextureAlphaMod(tex, 255);
}

void DrawLine(int x1, int y1, int x2, int y2, int c)
{
    if (gSw) { SW_DrawLine(x1, y1, x2, y2, c); return; }
    SDL_SetRenderDrawColor(renderer, (Uint8)Red(c), (Uint8)Green(c), (Uint8)Blue(c), (Uint8)(c & 0xFF));
    SDL_RenderDrawLine(renderer, x1, y1, x2, y2);
}

void DrawImageRotatedTint(int imageID, int x, int y, double angleDegree, double scale, int c)
{
    if (gSw) { SW_DrawImageRotatedTint(imageID, x, y, angleDegree, scale, c); return; }
    if (imageID <= 0 || imageID > imageCount) return;
    SDL_Texture *tex = images[imageID - 1].tex;
    if (!tex) return;
    double angle = fmod(angleDegree, 360.0);
    if (angle < 0.0) angle += 360.0;
    int dstW = (int)(images[imageID - 1].w * scale);
    int dstH = (int)(images[imageID - 1].h * scale);
    SDL_Rect dst = { x - dstW / 2, y - dstH / 2, dstW, dstH };
    SDL_SetTextureColorMod(tex, (Uint8)Red(c), (Uint8)Green(c), (Uint8)Blue(c));
    SDL_SetTextureAlphaMod(tex, (Uint8)(c & 0xFF));
    SDL_RenderCopyEx(renderer, tex, NULL, &dst, angle, NULL, SDL_FLIP_NONE);
    SDL_SetTextureColorMod(tex, 255, 255, 255);
    SDL_SetTextureAlphaMod(tex, 255);
}

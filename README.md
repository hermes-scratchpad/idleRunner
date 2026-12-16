# IdleRunner

Endlos scrollender, sich selbst spielender Platformer (Bildschirmschoner-Stil) in C,
auf Basis des hauseigenen `sdl_wrapper` (SDL2 + mitgelieferte Software-Rendering-Pipeline).

Der Pinguin läuft endlos nach rechts; die Welt wird prozedural als Tiles/Chunks generiert:
rechts entstehen neue Chunks, links rauswandernde werden verworfen (kein Backtracking).

## Build

    make            # -> ./idleRunner
    make tsan       # -> ./idleRunner-tsan (ThreadSanitizer-Build)
    make run        # Headless-Lauf (SDL_VIDEODRIVER=dummy + --software)

Voraussetzungen: gcc, make, SDL2, SDL2_image (pkg-config). Getestet mit gcc 14.2, SDL 2.32.

## Start / Optionen

    ./idleRunner --software [--workers N] [--seed N] [--fps N] [--shots DIR] \
                 [--maxsec N] [--w N --h N] [--noai] [--debug]

- `--software`       erzwingt die Software-Rendering-Pipeline (wie im Beispiel-main.c des Wrappers;
                     env `FORCE_SOFTWARE_RENDERING=1` wirkt ebenfalls). Ohne X-Display ist das
                     der sichere Pfad; headless setzt main.c den Modus automatisch.
- `--workers N`      Anzahl Tile-Worker-Threads (0 = automatisch: Kerne-1, max 8)
- `--seed N`         Welt-Seed (0 = zufällig); identischer Seed => identische Welt
- `--fps N`          Frame-Limit (0 = unbegrenzt)
- `--shots DIR`      speichert alle 5 s einen BMP-Screenshot nach DIR (für Tests/Doku)
- `--maxsec N`       nach N Sekunden sauber beenden (Tests); <0 = endlos
- `--noai`           KI aus: Welt läuft, Spieler stirbt an Gräben (Test des Respawn-Pfads)
- `--debug`          Debug-Overlay (Hazard-Spalten, Chunk-States) sofort aktiv; im Spiel mit `D`
- Tasten im Spiel: `ESC` Quit, `D` Debug, `R` neuen Welt-Seed (Restart der Pipeline)

Test-Hooks per env: `IDLE_RUNNER_NOAI=1`, `IDLE_RUNNER_DEBUG=1`, `IDLE_RUNNER_PROBE=1`
(probed die Spaltenhöhen unter dem Spieler auf der Konsole).

## Fenstergröße: Höhen-Skalierung + Generierungsgrenze

Das Spiel skaliert **uniform mit der Fensterhöhe**: `gS = winH / 720`
(bei 720 px Höhe ist alles 1:1, bei 1440 px alles 2x). Alle
Welt->Bildschirm-Umrechnungen laufen über `SC()`/`SWY()` in game.c;
Tiles bleiben quadratisch, Physik/KI/Tile-Pipeline rechnen unverändert
in Weltpixeln (Gameplay ist auflösungsunabhängig).

In der **Breite** wird einfach erweitert, wie bisher: sichtbar sind
`winW / gS` Weltpixel; ein breiteres Fenster zeigt mehr Welt.
Die rechte **Generierungsgrenze folgt der Fensterbreite live**:
`TileManager_SetViewW(winW)` wird aufgerufen, sobald sich die Breite
ändert; der Manager liest `viewW` atomar in jedem `ensure_range()`.
Damit gibt es auch bei >2000 px Breite (oder Live-Resize) keinen
"nicht generierten" Rand mehr.

## Architektur (Thread-Safety)

    Hauptthread (Simulation + Rendern)
        |  TileManager_Request(camX)   non-blockierend, Befehlsqueue (Mutex+Condvar)
        v
    Verwaltungs-/Manager-Thread
        - legt sofort ein DUMMY-Tile an (billige pure Gelädefunktion), damit der
          Hauptthread nie auf Generator-Wait läuft
        - evictet Chunks links raus (harte Obergrenze: 32 Slots, Zweierpotenz)
        - schiebt echte Aufträge in die Job-Queue
        v
    Worker-Pool (N Threads)
        - generieren echte Chunks als REINE Funktion (seed, chunkIndex), kein
          geteilter mutabler Zustand
        - publishen unter dem jeweiligen Slot-Mutex mit Generation-Check
          (stale Jobs nach Evict/Restart verwerfen sie selbst)

Regeln, die die Thread-Sicherheit tragen:
- Chunk-Inhalte entstehen funktional aus (seed, index); nie wird ein fremder
  Chunk mutabel gelesen.
- Jeder Slot-Mutex schützt genau einen Chunk; es werden niemals zwei Slot-Mutexe
  gleichzeitig gehalten (kein Deadlock-Pfad).
- Der Hauptthread kopiert sichtbare Chunks pro Frame einmal per `TileManager_CopyChunk`
  in seinen lokalen Cache; Physik, KI und Rendern arbeiten ausschließlich auf dieser
  Kopie (keine Locks im Game-Loop).
- Stats (done/evict/stale/queue) sind atomare Zähler; HUD liest sie mit einem Snapshot.
- Generation-Zähler invalidiert stale Jobs nach Eviction und Welt-Restart (`R`).

## Dateien

- `src/main.c`        CLI (`--software` wie im Wrapper-Beispiel), SDL-Init
- `src/game.c`        Spielschleife: Physik, Auto-Player-KI, Tag/Nacht, Parallax,
                      Partikel, HUD (5x7-Font), Debug-Overlay, Screenshots
- `src/tiles.c/.h`    Tile-Manager: Manager-Thread, Worker-Pool, Job-Queue, Slots
- `src/font5x7.h`     winziger Eigenbau-Font (keine TTF-Abhängigkeit)
- `sdl_wrapper/`      geklontes Rendering-Backend (unverändert)

## Verifiziert

- 100-s-Headless-Lauf: 60 fps, Pipeline stabil (Slots begrenzt, queue=0, Evict läuft)
- `--noai`: Tod/Respawn-Pfad exercising (33 Deaths in 60 s, keine Crashs)
- ThreadSanitizer-Build (`make tsan`, 40 s): 0 Races
- Farbschema des Wrappers: int `0xRRGGBBAA` (Alpha im unteren Byte!) — siehe COL6() in game.c
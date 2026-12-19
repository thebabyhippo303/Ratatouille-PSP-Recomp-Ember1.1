# Ratatouille-PSP-Recomp-Ember1.1


If you stumbled upon this you are viewing a live experiment! Hopefully your favorite games will be finished by us or others (feel free to fork!) Windows and Android come soon. Visit us @ nimbusrecomp.org

A Linux native static-recompilation port of **Disney-Pixar Ratatouille** (PSP, ULUS10247), built during a timed Nimbus bring-up task (Ember 1.1, 2026-12-17) with:

- **Nimbus Lifter Kit 07** — translates the game's PSP Allegrex executable to C
- **hashi-lib** — PSP disc (ISO/CSO) and memory-stick I/O
- **Eye of Providence v0.1** — shared renderer (PSP GE display-list decoder + EOP graphics backend)
- An original host runtime (`host/`) adapted from our UNI (ULUS10582) / Ben 10 bring-up hosts, extended with a real PSP **SAS mixer** (VAG voices, ADSR envelopes, pitch resampling) and **ATRAC3 decode** for streamed music

License: **GPL-3.0** for our contributions. Official tooling lives in its own repositories. See [PROVENANCE.md](PROVENANCE.md).

## Screenshots

| Launcher | Intro movie (decoded) |
|---|---|
| ![Launcher](screenshots/launcher.png) | ![Intro movie](screenshots/movie-disney.png) |

| Title screen | Gameplay |
|---|---|
| ![Title](screenshots/title.png) | ![Gameplay](screenshots/gameplay-apartment.png) |

![Gameplay further in](screenshots/gameplay-room2.png)

## No game code or assets are in this repository

This repo contains **only our own source and scripts**. It ships no ISO, no decrypted executable, no lifted core and no third-party binaries. The build scripts derive everything locally from **your own copy of the game disc** and the official tooling installed on your machine. (ULUS10247 ships a plain unencrypted `BOOT.BIN`, so — unlike UNI/Ben10 — no PPSSPP dump or PGD decryption step is needed.)

## Requirements

- Linux x86_64 with an X11 desktop
- `clang-20` (or `clang`), `gcc`, `cmake`, `make`, `git`, `7z` (p7zip-full), `python3`
- Development packages: X11 (`libx11-dev`), libpng (`libpng-dev`), ALSA (`libasound2-dev`), pthread, dl; FFmpeg headers/libs (`libavcodec-dev`, `libavutil-dev`) for movie + ATRAC3 decoding — `scripts/setup.sh` stages them into `tools/ffmpeg-dev` via `apt-get download` when not installed system-wide. Runtime uses the system `libavcodec.so.62`/`libavutil.so.60`.
- [Nimbus Lifter Kit 07](https://github.com/thebabyhippo303/Nimbus-Lifter) (`nimbus-lifter-07` checkout; set `NIMBUS_LIFTER`)
- [Eye of Providence v0.1](https://github.com/thebabyhippo303/eye-of-providence) (set `EOP_DIR`, or let `scripts/build_eop.sh` clone tag `v0.1.0`, bootstrap Dawn/dav1d and build `libsagas_live_graphics.so`; ~25 min first build)
- About 3 GB free disk for the lifted core

## Quick start

```sh
export NIMBUS_LIFTER=/path/to/nimbus-lifter-07
export EOP_DIR=/path/to/eye-of-providence-public

scripts/build_all.sh /path/to/Disney-Pixar\ Ratatouille\ \(USA\).iso
scripts/run.sh /path/to/Disney-Pixar\ Ratatouille\ \(USA\).iso

# or open the graphical launcher (PLAY, ISO picker, resolution/window/HUD/fullscreen settings)
scripts/launcher.sh

# optional: create a "Play Ratatouille" desktop shortcut (disc icon included)
python3 scripts/desktop.py
```

| Script | What it does |
|---|---|
| `scripts/setup.sh` | Clones/builds `hashi-lib` into `tools/`, locates the Lifter Kit and Eye of Providence |
| `scripts/make_core.sh ISO [--force]` | Extracts `PSP_GAME/SYSDIR/BOOT.BIN` from your ISO, runs `nimbus-lift --target psp` on it and compiles `lift/source/lifted.o` |
| `scripts/build_host.sh` | Compiles `host/*.c` and links against `lift/source/lifted.o`, hashi-lib and Eye of Providence |
| `scripts/run.sh ISO [opts]` | Launches `build/ratatouille_host` with the lifted core, your ISO and the memory-stick folder |
| `scripts/launcher.sh` | Opens the GTK3 graphical launcher (`launcher/launcher.py`) |

All generated data stays under `work/`, `lift/`, `build/` and `tools/`, which are git-ignored.

## Controls

Game pad (PSP):

| PSP | Key |
|---|---|
| D-pad | Arrow keys |
| Analog stick (move/steer) | `I` `J` `K` `L` or a gamepad (SDL3, hot-plugged) |
| Cross (confirm) | `Z` or `Space` |
| Circle | `X` |
| Square | `A` |
| Triangle | `S` |
| Start | `Enter` |
| Select | `BackSpace` |
| L / R | `Q` / `E` |
| Mute / volume down / up | `M` / `[` / `]` |
| Pause / resume | `P` (also auto-pauses on focus loss; `--background-play` disables) |
| Quit | `Escape` |

Host features:

| Key | Action |
|---|---|
| `F1` | Toggle the performance HUD (FPS, frame time, emulation time, internal resolution, window size) |
| `F2` | Cycle internal resolution: 1x (480x272) → 2x (960x544) → 3x (1440x816) → 4x (1920x1088) → 6x (2880x1632) → 8x / 4K (3840x2176) |
| `F11` or `Alt+Enter` | Toggle fullscreen |
| — | Window is resizable; the picture keeps its aspect ratio with black bars |

Extra host flags: `--scale N`, `--window WxH`, `--fullscreen`, `--no-hud`, `--no-audio`, `--volume 0..100`, `--no-gamepad`, `--background-play`, `--headless`, `--route` / `--input FILE` (scripted input for tests; text format `FIELD BUTTONS [LEN [LX LY]]`), `--record-input FILE`, `--fast-until FIELD`, `--shots` (PNG snapshots).

## Source layout

```
host/host.h        shared structures and host/ABI declarations
host/main.c        argument parsing, ELF/program loading, boot thread, shutdown
host/machine.c     fast guest memory, fiber threads with PSP priority scheduling,
                   virtual clock/vblanks, sync-object wake logic, watchdog, lifted-core hooks
host/hle.c         HLE services (ThreadMan incl. full mutexes, semaphores, event flags,
                   callbacks, lwmutex, SysMem, IO incl. directories, savedata/OSK utility,
                   audio channel pacing + capture, ATRAC3plus streaming, sceGe/sceDisplay/
                   sceCtrl/sceUmd, sceMpeg stubs, misc stubs)
host/hle_table.h   import NID/stub table for ULUS10247 (generated by tools/gen_hle_table.py)
host/sas.c/.h      PSP SAS mixer: 32 voices, VAG decoding, ADSR envelopes, pitch resampling
host/audio.c/.h    ALSA playback thread; captures guest sceAudio PCM (SAS + direct), volume/mute/flush handling (stem lineage)
host/input.c       field-based input engine: keyboard + gamepad + scripted routes + recording
host/gamepad.cpp/.h  optional SDL3 gamepad (dlopen), PSP button/stick mapping via EOP input engine
host/atrac.c/.h    ATRAC3/ATRAC3plus decoding via system libavcodec (dlopen, graceful fallback)
host/mpeg.c        sceMpeg movie playback (demux/decode, stem lineage)
host/input.c       field-based input engine (keyboard + gamepad + scripted routes + recording)
host/gamepad.cpp   optional SDL3 gamepad (dlopen), PSP mapping via EOP input engine
host/eop/          vendored tex_decode.c with the PSP DXT block-layout fix
host/ge.c          GE display-list decoder driving, Eye of Providence submission,
                   X11 presentation, HUD, resolution selector, fullscreen
launcher/          GTK3 graphical launcher
scripts/           setup / core / host build / run scripts
tools/             gen_hle_table.py (HLE table generator)
```

## Bring-up notes (Ember 1.1, timed task)

- ULUS10247 is a plain-EBOOT title: `BOOT.BIN` lifts directly with Nimbus Lifter Kit 07 (825,726 instructions, 13,811 functions, 0 unsupported). No PGD/INSDIR decryption.
- Two host bugs from the UNI lineage had to be fixed to boot this title:
  - Timed event-flag / thread-end waits never woke on timeout in the scheduler (missing deadline wakeups) — the game's async file loader deadlocked.
  - The fiber slice loop silently refilled the CPU budget at function-return boundaries, so a spinning thread starved every other thread and froze virtual time — the game appeared hung in a polling loop. Budget expiry now always goes through the scheduler.
- `sceKernelVolatileMemTryLock(type, *addr, *size)` argument order fixed after a first-boot segfault traced to the size being written into the address slot.
- Movies: `sceMpeg` is implemented in `host/mpeg.c` (adapted from our OutRun 2006 stem host): guest ring-buffer callback sectors are demuxed (MPEG-PS), H.264 video decoded with libavcodec and colour-converted into the guest buffer, ATRAC3plus audio decoded via `host/atrac.c`. The guest DMAC-copies frames into VRAM and flips with no GE draws; `host/ge.c` presents such VRAM framebuffers directly on those vblanks. Earlier stub sizing (4 MB query) made the game skip its movies; the correct 64 KB value plus real decode plays them.
- Audio: SAS voices (VAG SFX/loops) are mixed by `host/sas.c` and played via ALSA; streamed BGM is decoded from ATRAC3 by `host/atrac.c` through the system `libavcodec` (dlopen; audio is silent for streams if unavailable). Channel busy/backpressure follows PSP semantics: non-blocking output returns `SCE_ERROR_AUDIO_CHANNEL_BUSY` while a buffer is still playing, and the game's VoiceThread falls back to blocking output to pace itself.
- Saves: the savedata utility handles AUTOLOAD/AUTOSAVE/LOAD/SAVE/LISTLOAD/LISTSAVE/LIST modes against the memory-stick folder. The game keeps a 181-byte profile at `SAVEDATA/ULUS10247/DATA.BIN` (magic + settings/progress fields, written atomically at New Game) and story slots `ULUS10247DATA00..03/DATA.BIN` via LISTLOAD — a slot existing makes a RESUME item appear on the title screen, and LOAD reads the slot file into the guest buffer (verified). The game places CCheckpoint volumes per level (DATA00–07 story slots, autosave flow strings present in the executable); scripted/guided play reached the pantry and the Skinner chase trigger at the kitchen threshold (~24–35k fields, cutscenes included) without crossing one — evading the chase and completing level 1 needs skilled play beyond blind routes (scripted attempts wedge on door-frame/furniture geometry; idle-hiding does not advance the chase), so a story-slot checkpoint write + RESUME restore remain unverified end-to-end.

## Performance

Measured on the bring-up laptop (22 threads, software Vulkan under Xvfb):
headless uncapped ≈157 display fields/s (3,600 fields in 22.9 s wall);
windowed presentation paces to 60 fps with absolute deadlines. The HUD
shows FPS (presents/s), DRAW (fields/s with new GE draws), frame and
emulation ms, and the internal/window sizes.

## Smoke test

```sh
python3 tests/replay.py "/path/to/Disney-Pixar Ratatouille (USA).iso"
```

Runs headless from a blank memory stick: boot → movies → title →
New Game → stick-driven run; asserts the exit counters and leaves
captured PNGs under `work/replay-*/` for visual inspection.

## Timeline (timed bring-up, Owner's clock)

T0 = 05:16 CST. First playable push (title → 3D gameplay, keyboard input,
silent audio) at ~T+56m. Subsequent stem-harvested improvements, each
committed and pushed separately: real sceMpeg movies + VRAM-direct
present (T+3h54m), stem audio flush/volume (T+4h08m), SDL3 gamepad +
analog stick input engine (T+4h10m), PSP DXT tex_decode fix (T+4h12m),
machine pacing/ELF hardening (T+4h14m), atomic saves (T+4h16m),
pause/focus handling, memstick devctl, launcher cover/volume,
repeat-last-frame quiet-vblank presents, replay smoke test, README
screenshots — all verified by running the built host (route-driven
progression past 17,000 fields with zero decoder errors).

## Current status

- Boots through the memory-stick notice, logo and intro movies, title menu (New Game / Load Game / Multiplayer / Options all render), into 3D gameplay with Remy controllable (D-pad and analog stick verified by scripted input, keyboard verified live, SDL3 gamepad supported; camera follows).
- Rendering: full GE display lists submitted through Eye of Providence (438,750 draws over a 17,000-field session, 0 decoder errors); internal resolution selector 1x–8x/4K, fullscreen, resizable aspect-fit window, pause on P/focus loss.
- Audio: SAS SFX/loop voices audible through ALSA; ATRAC3 menu BGM and movie audio decoding with healthy levels. Ad-hoc networking services are stubbed (no multiplayer transport in this port).
- Movies verified on screen (Disney/Pixar logo intro, copyright card) with decoded audio. A full-disc audio scan (host decoder harness against every BGM AT3, SND0, PMF movie track and sampled VBK banks) found: all BGM/SND0 and PMF movie audio decode cleanly; VBK voice banks use the channel-unit extension + GHA amplitude mode 0, which FFmpeg 8.0's atrac3plus decoder does not implement (the plain atrac3 decoder rejects them without extradata and cannot decode plus channel units) — VBK dialogue packets using those features degrade to silence/garbage. VBK banks were not loaded during ~38k fields of play to the kitchen threshold, so impact is confined to later dialogue. Remaining gaps: font glyphs are stubbed (menus use the game's bitmap fonts); a few PSP services remain minimal stubs.

## License and provenance

Our host runtime, SAS mixer, audio/ATRAC layers, scripts and launcher are licensed **GPL-3.0-or-later** (see `LICENSE`). They adapt our earlier UNI/Ben10 bring-up hosts and are original work for this task; the SAS/ATRAC behaviour follows public PSP documentation and reference implementations (see `PROVENANCE.md`). The external tools (Nimbus Lifter, hashi-lib, Eye of Providence) are not bundled and remain under their own terms.

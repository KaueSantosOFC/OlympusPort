# OlympusPort

**English** · [Português (Brasil)](README.pt-BR.md) · [Español](README.es.md)

[![ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/U7K62C1YBT)
[![GitHub Sponsors](https://img.shields.io/badge/GitHub_Sponsors-support-ea4aaa?logo=githubsponsors&logoColor=white)](https://github.com/sponsors/KaueSantosOFC)

**God of War III Remastered** (PS4) statically recompiled for the **Nintendo Switch**.

The game's x86-64 code is translated to C and compiled for the Switch's ARM CPU, a native runtime replaces the PS4
system libraries, and the game's GPU commands and shaders are translated to the Switch's GPU
([deko3d](https://github.com/devkitPro/deko3d)). It is not an emulator: the game runs as a native Switch program.

> **No game files are included**, nor anything derived from them (translated code, executable image, shader caches).
> Everything is generated on your computer from **your own** PS4 dump (CUSA01623, update 01.02).
> This project is not affiliated with Sony Interactive Entertainment or Santa Monica Studio.
> God of War is a trademark of Sony Interactive Entertainment.

## Status

Playable, still in development. Known issues:

- Without the pre-compiled shader cache, effects stutter the first time they appear (see [Shaders](#shaders)).
- Heavy scenes (many effects, the view of Hades) drop to about 20 FPS; most of the game holds 30.
- The camera of the Poseidon fight sometimes drifts.
- Music sometimes overlaps at the end of a fight; occasional audio pops.

The full list (in Portuguese) is in [docs/switch/PENDENCIAS.md](docs/switch/PENDENCIAS.md).

## What you need

- A Switch with custom firmware ([Atmosphère](https://github.com/Atmosphere-NX/Atmosphere)) and
  [Sphaira](https://github.com/ITotalJustice/sphaira), to create the forwarder.
- Your dump of God of War III Remastered: **CUSA01623, update 01.02**, decrypted (see [The dump](#the-dump)).
- A PC with Windows, Linux or macOS, and:
  - [Python 3](https://www.python.org/downloads/) (on Windows, tick "Add python.exe to PATH" in the installer);
  - [Docker Desktop](https://www.docker.com/products/docker-desktop/) or [Podman](https://podman.io) (on Linux, the
    `podman` or `docker` package).
  - About 8 GB free for the build and about 24 GB for the game prepared for the SD card (`out/jogo_sd`); on the
    card it takes the same 24 GB.

Everything else (devkitPro, the compilers, Python packages) comes inside the build container, which is set up on the
first run.

## The dump

The generator expects the game folder as a PS4 dump tool extracts it:

```
CUSA01623/
├── eboot.bin        the executable, decrypted
├── sce_module/      libc.prx, libSceFios2.prx
├── sce_sys/         param.sfo (title CUSA01623, version 01.02)
├── EXEC/            WAD, CINEMATICS, SOUNDS... (the game data)
└── ENGLISH/  FRENCH/  PORTUGUESE/  SPANISH/
```

- **The update applied** (one folder at version 01.02) or **the base game and the update in folders apart**: both work.
  An update folder next to the game (for example `CUSA01623-app` and `CUSA01623-patch`) is found by itself.
- **`.pkg` files** must be extracted first. **An encrypted `eboot.bin`** is refused: the dump must be decrypted.
- The generator reads the folder and says what it found (title, version, update, `eboot.bin`, number of WAD files)
  before building anything. Only CUSA01623 was tested on the Switch.

## Building the package

### With the window (Windows, Linux, macOS)

1. Download this repository (**Code → Download ZIP**, then extract it; or `git clone`).
2. Start Docker Desktop (or Podman Desktop).
3. Open the generator:
   - **Windows:** double-click `gerar.bat`.
   - **Linux / macOS:** `./gerar.sh` (or `python3 gerar.py`). On Linux the window needs tkinter:
     `sudo dnf install python3-tkinter` (Fedora) or `sudo apt install python3-tk` (Debian, Ubuntu).
4. Choose your dump folder. The check panel shows what was found; fix anything marked ✗.
5. Optionally choose GOW3rehooked's `recipes-hash2-aes.bin` (see [Shaders](#shaders)).
6. Click **Build package**. The first time takes 10 to 20 minutes (the build image is downloaded and set up); later
   builds take about 5 minutes. The package ends up in `out/pacote`. With **Prepare the game for the SD card** ticked
   (the default), the game ready for the card ends up in `out/jogo_sd`: 10 to 20 more minutes the first time (the
   WADs are compressed), and only what changed after that.

### From the command line

```sh
./gerar.sh /path/to/CUSA01623                    # Linux / macOS
gerar.bat C:\dumps\CUSA01623                     # Windows
./gerar.sh /path/to/CUSA01623 --atualizacao /path/to/CUSA01623-patch   # update in a folder apart
./gerar.sh --de nro                              # rebuild only the NRO and the package
./gerar.sh /path/to/CUSA01623 --jogo-em /path/to/sdcard   # the game straight onto the SD card
./gerar.sh /path/to/CUSA01623 --com-bonus        # with the bonus videos (16 GB more)
./gerar.sh /path/to/CUSA01623 --sem-jogo         # only the package; you copy the dump yourself
```

`python3 gerar.py --help` and `./gerar.sh --help` list every option. Steps, in order (`scripts/pacote.py`; their
names for `--de`/`--ate` are `imagem`, `codigo`, `uam`, `gpulib`, `nro`, `pacote`, `jogo`):

1. **image:** `scripts/prepare.py` and `scripts/link_modules.py` link the executable with the modules the game ships
   (`out/boot-linked.bin`).
2. **code:** `scripts/recompile_all.py` translates the game to C in `switch/source/game/`, then the passes optimize it:
   `direct_calls`, `game_hooks`, `frame_stages`, `abi_calls`, `live_calls`, `shuffles`, `spin_local`, `inline_leaves`,
   `pshufb_tbl`, `perm_neon`, `ret_rip`, `import_calls`.
3. **UAM**, **gpulib** and **NRO:** the console's shader compiler, the shader translation library and the NRO.
4. **package:** `out/pacote`, what goes on the SD card, with README.txt.
5. **game:** `out/jogo_sd`, the dump ready for the card: base and update merged, without the bonus videos (the
   behind-the-scenes videos of the main menu) and with the WADs compressed with LZ4 (`tools/wadz/wadz_pack.c`, in
   the format `switch/source/wadz.c` reads; each WAD is checked after it is compressed). 23 GB of WADs become about
   15 GB, and the console reads both kinds.

The dump and the generated code are checked against the tested build (`scripts/referencia.json`): with the same dump
the code comes out identical to the one that was tested. On Windows and macOS the build runs inside a container
volume (a folder shared with the container is slow there) and only the package is copied back; the game is written
straight to `out/jogo_sd`.

## Installing on the Switch

1. Copy the `switch` folder from `out/pacote` to the root of the SD card.
2. Copy the `switch` folder from `out/jogo_sd` to the root of the SD card: it is the game (about 24 GB). Without the
   bonus videos, picking one shows a notice and the game stays in the menu. Built with `--sem-jogo`: copy your dump
   to `sdmc:/switch/gow3/game/CUSA01623/` (base and update apart: copy the base, then the update over it); the game
   reads both compressed and plain WADs.
3. In Sphaira, create a forwarder of `sdmc:/switch/gow3/gow3_switch.nro` with the **39-bit address space** and
   **4 CPU cores**, and always start the game from it.

In game, **+** and **−** together open the options menu (resolution, FPS, clocks, overlay, cutscenes, diagnostics).
Alone, **+** is the controller's Options button (the upgrade menu) and **−** the touchpad click (the pause menu:
the game's options, photo mode, restart from the checkpoint, quit).

### Start screen, clocks and language

The start screen waits 30 seconds before it starts the game. **[A]** plays at once, **[Y]** pre-compiles the shaders,
**[X]** changes the language and **[−]** changes the clock mode; the last two stop the countdown.

- **Clock mode** (also on the menu's Clock tab, and it applies at once):
  - **Project default** (recommended): the game sets CPU 1785, GPU 768 and memory 1600 MHz while it runs.
  - **Manual**: the game leaves the clocks alone, so the ones from Horizon OC, sys-clk or the console apply. Pick it
    to use your own overclock profile.
- **Language**: Português, English, Español, or automatic (the console's language). It applies to the start screen
  and the options menu; the game's own text follows the language in the game's Options.

### Shaders

On the first start, **[Y]** on the start screen pre-compiles the whole game's shader cache on the console (about
an hour). It uses the recipes of [GOW3rehooked](https://github.com/cuesta4/GOW3rehooked)
(`recipes-hash2-aes.bin`, GPL v2 or later): download the file from there and choose it in the window (or
`--receitas <file>`), or copy it to `sdmc:/switch/gow3/`. Without the cache, shaders compile while you play.
When an update changes the shader translator (the release notes say so), run [Y] again: it reuses the modules that
did not change, so it takes less time.

**Do not share the package:** it is made from your copy of the game.

## Troubleshooting

| Message | What to do |
|---|---|
| Docker / Podman did not answer | Open Docker Desktop or Podman Desktop and wait for it to start. |
| `.pkg` files / no game found | Extract the game and choose the folder with `eboot.bin`. |
| `eboot.bin` is encrypted | The dump must be decrypted (eboot and modules in plain form). |
| The update is missing | Apply the 01.02 update, or choose its folder in "Update". |
| A step failed | The full log is in `out/gerar.log`. Open an issue with it (it holds no game data). |

## Repository layout

| Folder | Contents |
|---|---|
| `gerar.py`, `gerar.sh`, `gerar.bat` | The generator (window and command line) |
| `scripts/` | Dump preparation, code generation and its passes, `pacote.py` (the build steps) |
| `tools/x64recomp` | The static x86-64 → C recompiler |
| `switch/source` | The Switch runtime: PS4 libraries, threads, memory, GPU commands, audio, menus |
| `switch/gpulib` | Shader translation and the deko3d renderer |
| `src/` | Parts of the PC port's runtime used on the Switch |
| `gpu/` | Vendored shadPS4 (shader recompiler and GPU definitions) |
| `tools/aot`, `tools/recipes` | Shader pre-loading (PC and console) |
| `tools/` | Console test and measurement tools ([sys-botbase](https://github.com/masagrator/sys-botbase)), profiles |
| `third_party/` | Vendored dependencies |
| `docs/switch` | Development diary, plan and open issues (Portuguese) |

The tools that talk to the console read its IP from `SWBOT_IP` or from `tools/console_ip.txt` (a local file, kept out
of git). If you change a pass, test the build and record the new reference with `./gerar.sh --gravar-referencia`.

## Support the project

If the port helped you and you want to support its development: [Ko-fi](https://ko-fi.com/U7K62C1YBT) or
[GitHub Sponsors](https://github.com/sponsors/KaueSantosOFC).

## Credits and license

This project grew out of Felipe Prado's PC port of God of War III Remastered
([SpartanPort](https://github.com/FelipePrado0/SpartanPort)), which comes from deadinside28's
[bloodborne_pc](https://github.com/deadinside28/bloodborne_pc) and [Supermedo](https://github.com/Supermedo/bloodborne_pc)'s
Windows port. Shader variant catalog, recipes and several game fixes come from cuesta4's
[GOW3rehooked](https://github.com/cuesta4/GOW3rehooked). The full list of credits and third-party licenses is in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

GNU GPL v2 or later ([LICENSE](LICENSE)). Third-party components keep their own licenses.

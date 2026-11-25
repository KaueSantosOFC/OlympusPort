gow3_preload - shader pre-loading cache for the God of War III Switch port
==========================================================================

Builds, before you play, every shader program the game will ask for, so the game does not stop to
compile them while you play (the "SH" waits). It reads YOUR OWN copy of the game on your PC and
writes four files for the Switch SD card. Nothing from the game ships with this tool, and the files
it writes are derived from your game files: do not share them.

Requirements
------------
- Linux x86-64, or Windows 10/11 with WSL2 (run it inside the Linux shell). Any x86-64 CPU with
  AES-NI (every Intel/AMD CPU from the last ~12 years).
- Your dump of God of War III Remastered (CUSA01623, update 01.02), extracted: the folder with the
  .WAD files, usually .../CUSA01623/EXEC/WAD/PS4_LE, and the dump's eboot.bin three folders above it
  (.../CUSA01623/eboot.bin). From the WADs and the eboot the tool derives every draw configuration the
  game's own data implies (techniques, materials, textures, meshes): the programs of places nobody has
  played yet. Without eboot.bin it falls back to the recipes alone.
- Optional, recommended: GOW3rehooked's recipes file, assets/shader_cache/recipes-hash2-aes.bin from the
  GOW3rehooked repository (hashes, register values and formats, no game data). With it the cache also
  holds the programs recorded in play there. Without it, pass any path that does not exist (e.g. none).
- About 2 GB of free disk for the output and the work folder.
- Time: about 15 minutes with 12 threads (longer with fewer).

Usage
-----
    ./gow3_preload <WAD folder> <recipes-hash2-aes.bin> <output folder> [receitas_proprias.tsv ...] [-j threads]

Example:
    ./gow3_preload ~/gow3/CUSA01623/EXEC/WAD/PS4_LE ~/GOW3rehooked/assets/shader_cache/recipes-hash2-aes.bin ~/gow3_cache

It prints four steps: scanning the WADs (with a "contrato:" line: the configurations found in the
game's data), reading the recipes, building (with a progress line every 15 s) and joining. -j sets the number of processes (default: all CPU threads).

Installing on the Switch
------------------------
Copy these four files from the output folder to sdmc:/switch/gow3/ :
    tcache_aot.bin   tcache_aot.idx   dksh_pack.bin   dksh_pack.idx
Delete (or rename) the old dksh_pack.bin and dksh_pack.idx on the SD first: DBI's MTP cannot overwrite
files. The "work" folder in the output folder can be deleted afterwards.

The cache belongs to the game build (NRO) released with this tool. With another NRO the game logs
"cache AOT de outra versao do tradutor: ignorado" and compiles as before: run the tool of that release.

Making it better each time you play
-----------------------------------
Every program the game still had to compile is written to sdmc:/switch/gow3/receitas_proprias.tsv.
Copy that file to the PC and add it at the end of the command line: the next cache includes those
programs too. (To stop writing it, create an empty file sdmc:/switch/gow3/dk_sem_receitas.)

Licenses
--------
Built from the port's sources: the shadPS4 shader recompiler, GOW3rehooked's hashing and its shader
catalog/contract (tools/aot/contrato.cpp) (GPL-2.0 or later), UAM / Mesa (MIT), SPIRV-Cross (Apache-2.0), sirit (MIT), xxHash (BSD-2-Clause).

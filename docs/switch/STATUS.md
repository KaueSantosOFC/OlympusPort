# GOW3 NX — status (11 Dec 2026)

Estimates for our own tracking, not measurements (see the progress log for the numbers behind them, and
[PENDENCIAS.md](PENDENCIAS.md) for what is still open).

```text
Analysis & tooling          ██████████  100 %   recompiler, profiler, live commands, in-game A/B
Boot (start → menu → game)  ██████████  100 %   menu ~60 fps
CPU (x86-64 → ARM64)        █████████▌   95 %   whole EBOOT recompiled, NEON for the hot SIMD forms
PS4 system layer (HLE)      █████████▏   92 %   threads, memory, files, pad, Ajm; scheduler still tuned
Graphics (GCN → deko3d)     █████████░   90 %   chest wall from afar, skirts jumping, menu lightning on Kratos' face
Audio                       ████████▌░   85 %   music overlapping at the end of the Poseidon fight, occasional pops
Stability                   █████████░   90 %   long sessions with no crash; shader pre-compiling [Y] completes
Performance (30 fps stock)  ███████░░░   70 %   most areas 30, Olympia fights 26–28, heaviest scenes ~20
Game verified               ████░░░░░░   40 %   start → the city of Olympia
```

**Overall: ~74%** (technical base 50%, performance 25%, game verified 25%).

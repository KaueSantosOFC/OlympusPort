# GOW3 NX — status (19 Nov 2026)

Estimates for our own tracking, not measurements (see the progress log for the numbers behind them).

```text
Analysis & tooling          ██████████  100 %   recompiler, profiler, live commands, in-game A/B
Boot (start → menu → game)  ██████████  100 %   menu ~60 fps
CPU (x86-64 → ARM64)        █████████▌   95 %   whole EBOOT recompiled, NEON for the hot SIMD forms
PS4 system layer (HLE)      █████████▏   92 %   threads, memory, files, pad, Ajm; scheduler still tuned
Graphics (GCN → deko3d)     ████████▊░   88 %   chest wall from afar, skirts jumping
Audio                       ████████▌░   85 %   occasional pops in fights (being measured)
Stability                   █████████░   90 %   start → Hades with no crash
Performance (30 fps stock)  █████░░░░░   50 %   Hades 14, battle 15–17, lighter areas 19–20
Game verified               ██▌░░░░░░░   25 %   start → past the realm of Hades
```

**Overall: ~65%** (technical base 50%, performance 25%, game verified 25%).

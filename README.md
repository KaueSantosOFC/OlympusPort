# OlympusPort

[![ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/U7K62C1YBT)
[![GitHub Sponsors](https://img.shields.io/badge/GitHub_Sponsors-apoie-ea4aaa?logo=githubsponsors&logoColor=white)](https://github.com/sponsors/KaueSantosOFC)

**God of War III Remastered** (PS4) recompilado estaticamente para o **Nintendo Switch**.

*English summary: a static recompilation of God of War III Remastered (PS4) to the Nintendo Switch. The game's
x86-64 code is translated to C and compiled for AArch64, a native runtime replaces the PS4 system libraries, and the
GPU command stream and GCN shaders are translated to [deko3d](https://github.com/devkitPro/deko3d). No game files are
included: everything is generated from your own dump. The documentation is in Portuguese.*

> **Nenhum arquivo do jogo está incluído**, nem nada derivado dele (código traduzido, imagem do executável, caches de
> shader). Tudo é gerado a partir da **sua** dump do PS4 (CUSA01623, atualização 01.02).
> Este projeto não tem relação com a Sony Interactive Entertainment nem com o Santa Monica Studio.
> God of War é marca da Sony Interactive Entertainment.

## Como funciona

- **CPU:** `tools/x64recomp` traduz o `eboot.bin` (ligado aos módulos que vêm com o jogo por
  `scripts/link_modules.py`) para C, função por função, em `switch/source/game/`. Depois, passadas sobre o código
  gerado o deixam rápido no ARM: registradores x86 viram variáveis locais (`promote_regs.py`), chamadas seguem a
  convenção System V (`abi_calls.py`, `live_calls.py`), embaralhamentos de vetores viram uma instrução NEON
  (`shuffles.py`, `pshufb_tbl.py`), folhas pequenas são inlinadas (`inline_leaves.py`). Patches e ganchos do jogo
  (`game_patches.py`, `game_hooks.py`) são reaplicados a cada geração.
- **Sistema:** `switch/source` substitui as bibliotecas do PS4: threads do jogo em corrotinas sobre os núcleos do
  console, memória sob demanda (`lazy_mem.c`), arquivos, controle, áudio (ATRAC9 com
  [LibAtrac9](https://github.com/Thealexbarney/LibAtrac9)), vídeo (FFmpeg) e saves.
- **GPU:** `hle_gnm.c` interpreta os comandos PM4 do jogo; `switch/gpulib` traduz os shaders GCN com o recompilador
  do [shadPS4](https://github.com/shadps4-emu/shadPS4) (GCN → SPIR-V), o
  [SPIRV-Cross](https://github.com/KhronosGroup/SPIRV-Cross) (SPIR-V → GLSL) e o
  [UAM](https://github.com/devkitPro/uam) (GLSL → código do Maxwell), e desenha com o deko3d.
- **Shaders pré-carregados:** `tools/aot` gera o cache de shaders do jogo inteiro antes de jogar, no PC ou no próprio
  console ([Y] na tela inicial).

## O que você precisa

- Um Switch com firmware customizado (Atmosphère) e o [Sphaira](https://github.com/ITotalJustice/sphaira) para criar
  o forwarder (espaço de endereços de 39 bits e 4 núcleos).
- A sua dump de God of War III Remastered: CUSA01623, atualização 01.02 (a pasta com `eboot.bin`, `sce_module`,
  `sce_sys` e `EXEC`).
- Um PC com Linux, [Podman](https://podman.io) (o build roda no contêiner `devkitpro/devkita64`) e Python 3.

## Gerar e instalar

> O script único que faz tudo a partir da dump está em construção. Até lá, os passos são estes (detalhes em
> `docs/switch/`):

1. `scripts/prepare.py` e `scripts/link_modules.py`: a imagem do executável ligada aos módulos (`boot-linked.bin`).
2. `scripts/recompile_all.py`: o código traduzido em `switch/source/game/`.
3. Passadas, nesta ordem: `game_patches.py`, `promote_regs.py`, `abi_calls.py`, `live_calls.py`, `shuffles.py`,
   `spin_local.py`, `inline_leaves.py`, `pshufb_tbl.py`, `game_hooks.py`.
4. O UAM do console (`tools/uam_build/build_switch.py`), a biblioteca de shaders (`switch/gpulib`, CMake) e o NRO
   (`make` em `switch/`), no contêiner do devkitPro.
5. No cartão SD: `sdmc:/switch/gow3/gow3_switch.nro`, `boot-linked.bin` e a dump em
   `sdmc:/switch/gow3/game/CUSA01623/`. No Sphaira, crie o forwarder do NRO e abra sempre por ele.
6. Cache de shaders: [Y] na tela inicial (cerca de 45 minutos no console) ou `tools/aot` no PC. O [Y] usa também as
   receitas do [GOW3rehooked](https://github.com/cuesta4/GOW3rehooked) (`recipes-hash2-aes.bin`, GPL v2 ou
   posterior), que você baixa de lá.

No jogo, **+** e **−** juntos abrem o menu de opções (resolução, FPS, clocks, overlay, cutscenes, diagnóstico).

## Estrutura

| Pasta | Conteúdo |
|---|---|
| `switch/source` | Runtime do Switch: HLE das bibliotecas do PS4, threads, memória, GNM, áudio, menus |
| `switch/gpulib` | Tradução de shaders e renderizador deko3d |
| `switch/uam` | Interface do UAM dentro do NRO |
| `src/` | Partes do runtime do port de PC usadas no Switch (Ajm, conteúdo, MP3, saves, serviços, vídeo) |
| `gpu/` | shadPS4 vendorizado (recompilador de shaders e definições da GPU) e os seus externos |
| `tools/x64recomp` | Recompilador estático x86-64 → C |
| `scripts/` | Preparação da dump, geração do código e passadas sobre ele |
| `tools/aot`, `tools/recipes` | Pré-carregamento de shaders (PC e console) |
| `tools/` | Ferramentas de teste e medição no console (sys-botbase), perfis, benchmarks |
| `third_party/` | Dependências vendorizadas (algumas com mudanças nossas, marcadas no código) |
| `docs/switch` | Diário de desenvolvimento, plano e pendências |

As ferramentas que falam com o console usam o [sys-botbase](https://github.com/masagrator/sys-botbase) e leem o IP de
`SWBOT_IP` ou de `tools/console_ip.txt` (arquivo local, fora do git).

## Apoie o projeto

Se o port te ajudou e quiser apoiar o desenvolvimento: [Ko-fi](https://ko-fi.com/U7K62C1YBT) ou
[GitHub Sponsors](https://github.com/sponsors/KaueSantosOFC).

## Créditos e licença

Este projeto nasceu do port de PC de God of War III Remastered de Felipe Prado
([SpartanPort](https://github.com/FelipePrado0/SpartanPort)), que vem do
[bloodborne_pc](https://github.com/deadinside28/bloodborne_pc) de deadinside28 e do port para Windows do
[Supermedo](https://github.com/Supermedo/bloodborne_pc). A lista completa de créditos e das licenças de terceiros
está em [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

GNU GPL v2 ou posterior ([LICENSE](LICENSE)). Os componentes de terceiros mantêm as suas licenças.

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
- Um PC com Linux e [Podman](https://podman.io) (ou Docker). Todo o build roda num contêiner
  (`tools/container/Containerfile`: o `devkitpro/devkita64` com as ferramentas do UAM e o `iced-x86`), então não é
  preciso instalar o devkitPro nem pacotes de Python. Cerca de 6 GB livres e uns 10 minutos na primeira vez.

## Gerar e instalar

```sh
git clone https://github.com/KaueSantosOFC/OlympusPort.git
cd OlympusPort
./gerar.sh /caminho/da/sua/dump/CUSA01623
```

O `gerar.sh` faz tudo, em ordem (`scripts/pacote.py --help` explica cada etapa):

1. **imagem:** `scripts/prepare.py` e `scripts/link_modules.py` ligam o executável aos módulos que vêm com o jogo
   (`out/boot-linked.bin`).
2. **codigo:** `scripts/recompile_all.py` traduz o jogo para C em `switch/source/game/` e as passadas o otimizam, na
   ordem em que foram feitas: `direct_calls`, `game_hooks`, `frame_stages`, `abi_calls`, `live_calls`, `shuffles`,
   `spin_local`, `inline_leaves`, `pshufb_tbl`.
3. **uam**, **gpulib** e **nro:** o compilador de shaders do console, a biblioteca de tradução de shaders e o NRO.
4. **pacote:** `out/pacote/`, o que vai para o cartão SD, com um `LEIA-ME.txt`.

A dump e o código gerado são conferidos com o build testado (`scripts/referencia.json`): com a mesma dump, o código
sai idêntico ao que foi testado. Depois de mudar só o runtime, `./gerar.sh --de nro` refaz o NRO e o pacote.

No console:

1. Copie a pasta `switch` de `out/pacote/` para a raiz do cartão SD, e a sua dump para
   `sdmc:/switch/gow3/game/CUSA01623/`.
2. No Sphaira, crie o forwarder de `sdmc:/switch/gow3/gow3_switch.nro` (39 bits, 4 núcleos) e abra sempre por ele.
3. Shaders: [Y] na tela inicial pré-compila o cache do jogo inteiro (cerca de 45 minutos). Ele usa as receitas do
   [GOW3rehooked](https://github.com/cuesta4/GOW3rehooked) (`recipes-hash2-aes.bin`, GPL v2 ou posterior): baixe de
   lá e passe com `./gerar.sh <dump> --receitas <arquivo>`, ou copie para `sdmc:/switch/gow3/`. Sem o cache, os
   shaders compilam enquanto você joga.

O pacote vem da sua cópia do jogo: não o distribua.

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

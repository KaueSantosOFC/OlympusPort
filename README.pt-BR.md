# OlympusPort

[English](README.md) · **Português (Brasil)** · [Español](README.es.md)

[![ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/U7K62C1YBT)
[![GitHub Sponsors](https://img.shields.io/badge/GitHub_Sponsors-apoie-ea4aaa?logo=githubsponsors&logoColor=white)](https://github.com/sponsors/KaueSantosOFC)

**God of War III Remastered** (PS4) recompilado estaticamente para o **Nintendo Switch**.

O código x86-64 do jogo é traduzido para C e compilado para a CPU ARM do Switch, um runtime nativo substitui as
bibliotecas do sistema do PS4, e os comandos de GPU e os shaders do jogo são traduzidos para a GPU do Switch
([deko3d](https://github.com/devkitPro/deko3d)). Não é um emulador: o jogo roda como um programa nativo do Switch.

> **Nenhum arquivo do jogo está incluído**, nem nada derivado dele (código traduzido, imagem do executável, caches de
> shader). Tudo é gerado no seu computador a partir da **sua** dump do PS4 (CUSA01623, atualização 01.02).
> Este projeto não tem relação com a Sony Interactive Entertainment nem com o Santa Monica Studio.
> God of War é marca da Sony Interactive Entertainment.

## Estado

Jogável, ainda em desenvolvimento. Problemas conhecidos:

- Sem o cache de shaders pré-compilado, os efeitos travam um pouco na primeira vez que aparecem (veja
  [Shaders](#shaders)).
- Cenas pesadas (muitos efeitos, a vista de Hades) caem para uns 20 FPS; a maior parte do jogo segura 30.
- A câmera da luta com Poseidon às vezes se afasta.
- A música às vezes se sobrepõe no fim de uma luta; estalos de áudio ocasionais.

A lista completa está em [docs/switch/PENDENCIAS.md](docs/switch/PENDENCIAS.md).

## O que você precisa

- Um Switch com firmware customizado ([Atmosphère](https://github.com/Atmosphere-NX/Atmosphere)) e o
  [Sphaira](https://github.com/ITotalJustice/sphaira), para criar o forwarder.
- A sua dump de God of War III Remastered: **CUSA01623, atualização 01.02**, descriptografada (veja
  [A dump](#a-dump)).
- Um PC com Windows, Linux ou macOS, e:
  - [Python 3](https://www.python.org/downloads/) (no Windows, marque "Add python.exe to PATH" no instalador);
  - [Docker Desktop](https://www.docker.com/products/docker-desktop/) ou [Podman](https://podman.io) (no Linux, o
    pacote `podman` ou `docker`).
  - Uns 8 GB livres para o build e uns 24 GB para o jogo preparado para o cartão SD (`out/jogo_sd`); no cartão
    ele ocupa os mesmos 24 GB.

Todo o resto (devkitPro, compiladores, pacotes de Python) vem dentro do contêiner de build, montado na primeira vez.

## A dump

O gerador espera a pasta do jogo como as ferramentas de dump do PS4 a extraem:

```
CUSA01623/
├── eboot.bin        o executável, descriptografado
├── sce_module/      libc.prx, libSceFios2.prx
├── sce_sys/         param.sfo (título CUSA01623, versão 01.02)
├── EXEC/            WAD, CINEMATICS, SOUNDS... (os dados do jogo)
└── ENGLISH/  FRENCH/  PORTUGUESE/  SPANISH/
```

- **Com a atualização aplicada** (uma pasta só, na versão 01.02) ou **com o jogo base e a atualização em pastas
  separadas**: os dois funcionam. Uma pasta de atualização ao lado do jogo (por exemplo `CUSA01623-app` e
  `CUSA01623-patch`) é encontrada sozinha.
- **Arquivos `.pkg`** precisam ser extraídos antes. **Um `eboot.bin` criptografado** é recusado: a dump precisa estar
  descriptografada.
- O gerador lê a pasta e mostra o que encontrou (título, versão, atualização, `eboot.bin`, quantidade de WADs) antes
  de gerar qualquer coisa. Só a CUSA01623 foi testada no Switch.

## Gerar o pacote

### Pela janela (Windows, Linux, macOS)

1. Baixe este repositório (**Code → Download ZIP** e extraia; ou `git clone`).
2. Abra o Docker Desktop (ou o Podman Desktop).
3. Abra o gerador:
   - **Windows:** dois cliques em `gerar.bat`.
   - **Linux / macOS:** `./gerar.sh` (ou `python3 gerar.py`). No Linux a janela precisa do tkinter:
     `sudo dnf install python3-tkinter` (Fedora) ou `sudo apt install python3-tk` (Debian, Ubuntu).
4. Escolha a pasta da sua dump. O painel de verificação mostra o que foi encontrado; corrija o que estiver com ✗.
5. Se quiser, escolha o `recipes-hash2-aes.bin` do GOW3rehooked (veja [Shaders](#shaders)).
6. Clique em **Gerar pacote**. A primeira vez leva de 10 a 20 minutos (a imagem de build é baixada e montada); as
   seguintes, uns 5 minutos. O pacote fica em `out/pacote`. Com **Preparar o jogo para o cartão SD** marcado (o
   padrão), o jogo pronto para o cartão fica em `out/jogo_sd`: mais uns 10 a 20 minutos na primeira vez (os WADs são
   compactados), e só o que mudou nas seguintes.

### Pela linha de comando

```sh
./gerar.sh /caminho/da/CUSA01623                 # Linux / macOS
gerar.bat C:\dumps\CUSA01623                     # Windows
./gerar.sh /caminho/da/CUSA01623 --atualizacao /caminho/da/CUSA01623-patch   # atualização separada
./gerar.sh --de nro                              # refaz só o NRO e o pacote
./gerar.sh /caminho/da/CUSA01623 --jogo-em /caminho/do/cartao   # o jogo direto no cartão SD
./gerar.sh /caminho/da/CUSA01623 --com-bonus     # com os vídeos bônus (16 GB a mais)
./gerar.sh /caminho/da/CUSA01623 --sem-jogo      # só o pacote; a dump você copia
```

`python3 gerar.py --help` e `./gerar.sh --help` listam todas as opções. As etapas, em ordem (`scripts/pacote.py`;
os nomes para `--de`/`--ate` são `imagem`, `codigo`, `uam`, `gpulib`, `nro`, `pacote`, `jogo`):

1. **imagem:** `scripts/prepare.py` e `scripts/link_modules.py` ligam o executável aos módulos que vêm com o jogo
   (`out/boot-linked.bin`).
2. **código:** `scripts/recompile_all.py` traduz o jogo para C em `switch/source/game/`, e as passadas o otimizam:
   `direct_calls`, `game_hooks`, `frame_stages`, `abi_calls`, `live_calls`, `shuffles`, `spin_local`, `inline_leaves`,
   `pshufb_tbl`, `perm_neon`, `ret_rip`, `import_calls`.
3. **UAM**, **gpulib** e **NRO:** o compilador de shaders do console, a biblioteca de tradução de shaders e o NRO.
4. **pacote:** `out/pacote`, o que vai para o cartão SD, com o LEIA-ME.txt.
5. **jogo:** `out/jogo_sd`, a dump pronta para o cartão: base e atualização juntas, sem os vídeos bônus (Tesouros >
   Vídeos, os bastidores do jogo) e com os WADs compactados em LZ4 (`tools/wadz/wadz_pack.c`, no formato que
   `switch/source/wadz.c` lê; cada WAD é conferido depois de compactado). 23 GB de WADs viram uns 15 GB, e o
   console lê os dois tipos.

A dump e o código gerado são conferidos com o build testado (`scripts/referencia.json`): com a mesma dump, o código
sai idêntico ao que foi testado. No Windows e no macOS o build roda dentro de um volume do contêiner (lá, uma pasta
compartilhada com o contêiner é lenta) e só o pacote volta para a pasta; o jogo é gravado direto em `out/jogo_sd`.

## Instalar no Switch

1. Copie a pasta `switch` de `out/pacote` para a raiz do cartão SD.
2. Copie a pasta `switch` de `out/jogo_sd` para a raiz do cartão SD: é o jogo (uns 24 GB). Sem os vídeos bônus,
   escolher um deles mostra um aviso e o jogo continua no menu. Gerado com `--sem-jogo`: copie a sua dump para
   `sdmc:/switch/gow3/game/CUSA01623/` (base e atualização separadas: copie a base e depois a atualização por cima);
   o jogo lê os WADs compactados e os originais.
3. No Sphaira, crie um forwarder de `sdmc:/switch/gow3/gow3_switch.nro` com **espaço de endereços de 39 bits** e
   **4 núcleos**, e abra o jogo sempre por ele.

No jogo, **+** e **−** juntos abrem o menu de opções (resolução, FPS, clocks, overlay, cutscenes, diagnóstico).
Sozinhos, **+** é o botão Options do controle (o menu de melhorias) e **−** o clique do touchpad (o menu de pausa:
opções do jogo, modo foto, reiniciar do checkpoint, sair).

### Tela inicial, clocks e idioma

A tela inicial espera 30 segundos antes de abrir o jogo. **[A]** joga na hora, **[Y]** pré-compila os shaders,
**[X]** troca o idioma e **[−]** troca o modo de clock; esses dois param a contagem.

- **Modo de clock** (também na aba Clock do menu, e vale na hora):
  - **Padrão do projeto** (recomendado): o jogo usa CPU 1785, GPU 768 e memória 1600 MHz enquanto roda.
  - **Manual**: o jogo não mexe nos clocks, e valem os do Horizon OC, do sys-clk ou do console. Escolha este para usar
    o seu próprio perfil de overclock.
- **Idioma**: Português, English, Español ou automático (o idioma do console). Vale para a tela inicial e o menu de
  opções; o texto do jogo segue o idioma das Opções do próprio jogo.

### Shaders

Na primeira abertura, **[Y]** na tela inicial pré-compila o cache de shaders do jogo inteiro no console (cerca
de uma hora). Ele usa as receitas do [GOW3rehooked](https://github.com/cuesta4/GOW3rehooked)
(`recipes-hash2-aes.bin`, GPL v2 ou posterior): baixe o arquivo de lá e escolha na janela (ou `--receitas <arquivo>`),
ou copie para `sdmc:/switch/gow3/`. Sem o cache, os shaders compilam enquanto você joga.
Quando uma atualização muda o tradutor de shaders (as notas da versão avisam), faça o [Y] de novo: ele reaproveita os
módulos que não mudaram e leva menos tempo.

**Não distribua o pacote:** ele é feito da sua cópia do jogo.

## Problemas comuns

| Mensagem | O que fazer |
|---|---|
| Docker / Podman não respondeu | Abra o Docker Desktop ou o Podman Desktop e espere iniciar. |
| Arquivos `.pkg` / jogo não encontrado | Extraia o jogo e escolha a pasta com o `eboot.bin`. |
| `eboot.bin` criptografado | A dump precisa estar descriptografada (eboot e módulos em texto claro). |
| Falta a atualização | Aplique a atualização 01.02, ou escolha a pasta dela em "Atualização". |
| Uma etapa falhou | O log completo está em `out/gerar.log`. Abra uma issue com ele (não tem dados do jogo). |

## Estrutura do repositório

| Pasta | Conteúdo |
|---|---|
| `gerar.py`, `gerar.sh`, `gerar.bat` | O gerador (janela e linha de comando) |
| `scripts/` | Preparação da dump, geração do código e as passadas, `pacote.py` (as etapas do build) |
| `tools/x64recomp` | O recompilador estático x86-64 → C |
| `switch/source` | O runtime do Switch: bibliotecas do PS4, threads, memória, comandos de GPU, áudio, menus |
| `switch/gpulib` | Tradução de shaders e o renderizador deko3d |
| `src/` | Partes do runtime do port de PC usadas no Switch |
| `gpu/` | shadPS4 vendorizado (recompilador de shaders e definições da GPU) |
| `tools/aot`, `tools/recipes` | Pré-carregamento de shaders (PC e console) |
| `tools/` | Ferramentas de teste e medição no console ([sys-botbase](https://github.com/masagrator/sys-botbase)), perfis |
| `third_party/` | Dependências vendorizadas |
| `docs/switch` | Diário de desenvolvimento, plano e pendências |

As ferramentas que falam com o console leem o IP dele de `SWBOT_IP` ou de `tools/console_ip.txt` (arquivo local,
fora do git). Se você mudar uma passada, teste o build e grave a nova referência com `./gerar.sh --gravar-referencia`.

## Apoie o projeto

Se o port te ajudou e você quiser apoiar o desenvolvimento: [Ko-fi](https://ko-fi.com/U7K62C1YBT) ou
[GitHub Sponsors](https://github.com/sponsors/KaueSantosOFC).

## Créditos e licença

Este projeto nasceu do port de PC de God of War III Remastered de Felipe Prado
([SpartanPort](https://github.com/FelipePrado0/SpartanPort)), que vem do
[bloodborne_pc](https://github.com/deadinside28/bloodborne_pc) de deadinside28 e do port para Windows do
[Supermedo](https://github.com/Supermedo/bloodborne_pc). O catálogo de variantes de shader, as receitas e várias
correções do jogo vêm do [GOW3rehooked](https://github.com/cuesta4/GOW3rehooked) de cuesta4. A lista completa de
créditos e das licenças de terceiros está em [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

GNU GPL v2 ou posterior ([LICENSE](LICENSE)). Os componentes de terceiros mantêm as suas licenças.

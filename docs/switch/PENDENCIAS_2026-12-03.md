# Pendências por urgência (03/12/2026, meta: repo público em 12/12/2026)

Regra do lançamento: nada derivado do jogo é distribuído. O repo leva código e ferramentas; quem baixar gera tudo
(código do jogo, boot-linked.bin, caches de shader) a partir da própria dump.

## Crítico (bloqueia o lançamento)

1. **Shaders em áreas novas (preditor de variantes)** — FEITO no PC (A274); falta instalar o cache no SD e jogar.
   - `tools/aot/contrato.cpp`: porte do catálogo/contrato do GOW3rehooked (GPL-2.0+) mais as regras aprendidas do livro
     do console. Lê técnicas, materiais, texturas e malhas dos WADs e o EBOOT, e gera um programa por configuração.
     Não depende de ninguém ter jogado a fase. Roda no preload do PC e no [Y] do console, na mesma varredura.
   - Regra nova no renderer: buffer de constantes vazio também é UBO (eliminou uma variante imprevisível).
   - Cobertura dos 3.170 programas reais do console: cache distribuído antes 94,3%; contrato sozinho 96,8%;
     receitas GOW3rehooked + contrato 99,05%.
   - Aberto: formato do stream da malha (~35 casos), passes do EBOOT, alguns modos mistos de passe.
   - [Y] no console com o contrato: funciona (97.536 programas, ~50 min). Vazamentos que o impediam de terminar
     corrigidos em A274c (walker de SRT e UAM); falta rodar o [Y] inteiro no console com o NRO dad58a08.
2. **Gerar tudo da dump por script** (`build_switch_package.sh` desatualizado): recompilação completa,
   `promote_regs`, `abi_calls`, `game_hooks`, `game_patches`, build do renderizador e do NRO, em contêiner. Conferir
   que a geração do zero reproduz o código atual (`diff_manual_edits.py`).
3. **Memória em sessões longas**: o heap livre cai de ~2 GB para ~220 MB em 25–34 min, porque os programas de shader
   nunca são liberados (1.846 em 34 min). Falta liberar os programas antigos (LRU por quadro de uso). A274c tirou o
   vazamento do UAM (~7–15 KB por compilação também no jogo); medir de novo numa sessão longa.
4. **Higiene do repo**:
   - `git init` e `.gitignore`. Ficam fora: `out/`, `switch/source/game`, caches, `.logs`, `third_party/_ext`
     e `boot-linked.bin`.
   - README do Switch e avisos de licença: GPL-2 da base; GOW3rehooked (receitas, catálogo, contrato); shadPS4;
     deko3d; LibAtrac9; xxHash.
   - Tirar caminhos pessoais (5 arquivos) e o IP do console (9 arquivos).

## Alto (experiência ruim, mas jogável)

5. **Câmera na luta POS400** (afasta ou anda para o lado; o usuário confirmou em 03/12 que ainda ocorre). Candidata:
   a correção de ritmo do passo do GOW3rehooked (45eeda3, StepFrame: um quadro de passo enquanto a folga do relógio
   cabe na fila). Usar o gravador de câmera (MENU_CAM) para confirmar.
6. **Picos de compilação** (12–20 fps durante as rajadas, com o núcleo 3 a 90%). O contrato deve tirar a maior parte;
   o que sobrar precisa de prioridade para o que está na tela e de limite de CPU.
7. **GPU 33 ms na luta** (plano A, VS do laço de luzes, já aprovado).
8. **Opção de Brilho sem efeito** — FEITO (A297): o gamma de `sceVideoOutAdjustColor` vai para um passe na
   apresentação, como no GOW3rehooked (49b77cf); testado no console.

## Médio

9. Corte de câmera nas cutscenes com passo variável (GOW3rehooked ac5499e).
10. Resolução dinâmica abaixo de 540p quebrada (fica desligada).
11. Cães do HDS600 morrendo ao nascer (GOW3rehooked ea3b6af): conferir se acontece aqui.
12. Parede do baú à distância, feixe de água, saias pulando.
13. Música sobreposta no fim das lutas e estalos de áudio.
14. sRGB item C.
15. Programas do EBOOT (passes de pós-processamento) fora do pré-carregamento: a ferramenta só acha código nos WADs.

## Baixo / depois do lançamento

16. Divisão do lock do HLE (item 4 do plano de CPU).
17. PGO de novo.
18. Cache DKSH comprimido com dicionário (ssasr-nx, ~6x menor no SD).
19. Nativos f_0x1fcab0 / f_0x1fc7c0.
20. Concluir a análise do EBOOT.
21. Degamma por view sRGB em vez de no shader, tirando o bit da especialização (reduz variantes; exige um cache novo).

# Progresso 2026-10-20 — correções de causa-raiz na recompilação

Continuação do trabalho do Gemini (parou em loop infinito despachando RVA 0x0 a partir de
`f_0x154150`). Em vez de novos remendos pontuais, foram corrigidas falhas sistêmicas do
recompilador e do runtime. Backups dos fontes anteriores em `.backup/`.

## Causas-raiz encontradas e corrigidas

| Problema | Efeito | Correção |
|---|---|---|
| **Construtores globais C++ nunca rodavam**: `.init` (DT_INIT = `0x20`) estava substituída por um stub `ret` | 1019 construtores (`.ctors` 0x3fc5b8–0x3fe588) ignorados → vtables nulas (despacho para RVA 0), dezenas de inicializações "manuais" no `main.c` | `f_0x20` agora é a tradução real; todos os 1019 construtores estão na tabela |
| **Jump tables (`switch`) não suportadas**: `jmp *%reg` virava `x64_dispatch` para o meio da função | "RVA não mapeado", máquina de estados do boot (`f_0x102530`) reiniciava | `tools/x64recomp/jumptables.py` + emissão de `switch/goto` no recompilador; `scripts/fix_jump_tables.py` |
| **`LZCNT`/`TZCNT` de 32 bits traduzidos como 64 bits** | capacidade de tabelas hash calculada errada (4 em vez de 32+) → loop infinito de *probe* em `f_0x1bd430` | recompilador corrigido; 49 ocorrências corrigidas nos fontes |
| **Funções truncadas** (só a 1ª instrução, sem `ret`) geradas por scripts antigos | pilha desbalanceada, "canary fail", remendos de snapshot de registradores | `scripts/audit_functions.py --fix` (64 regeneradas) |
| **Edições manuais que quebravam a pilha** (ex.: `push rbp` trocado por "guarda" em `f_0x17ba90`) | corrupção de pilha em cascata | `scripts/regen_edited.py` (114 regeneradas; HLE real preservado) |
| **Fronteiras de função incompletas** no `recompiled_startup.c` original (despacho para dentro da própria função + stubs "meio de função" como `f_0x17b45d`) | pilha corrompida, 1,7 mi de `__stack_chk_fail` | `scripts/fix_self_dispatch.py` |
| **Funções referenciadas só por dados** (vtables/callbacks) não recompiladas | despachos não mapeados para métodos virtuais | 2508 alvos de relocações → `recompiled_cluster14_*.c`/`cluster15_*` (tabela: 7719 entradas) |

## Ferramentas de diagnóstico adicionadas (runtime)

- **Verificação de balanço de pilha** em `x64_dispatch`: loga `[STACK IMBALANCE] RVA ... delta=...`
  quando uma função não desempilha exatamente o endereço de retorno.
- **Watchdog** (thread no núcleo 1): a cada 3 s loga RIP, últimos 32 RVAs, pilha de retorno e
  lista de heaps. Detecta travamentos silenciosos (loops sem chamadas).
  Obs.: com `-O2` os registradores do `ctx` podem estar "congelados" dentro de loops.
- **Watchpoint de memória**: criar `sdmc:/switch/gow3/watch.txt` com `heap <offset hex>` ou
  `image <offset hex>`; loga qual função alterou os 4 bytes observados.
- `add_cluster_auto.py --split N` divide clusters grandes em vários `.c` (compilação paralela).

## Estado atual e próximo passo

- Com as correções, o jogo chegou a configurar os WADs de nível (`Bas100`…`Bas400`, R_UI,
  R_LANG) numa das execuções.
- **Bloqueio atual: sistema de memória "falso" do `main.c`.** O `main.c` grava à mão globais de
  memória do motor (`0x46fea0`, `0x46feb0`, `0x4762e0`…) apontando para o buffer do heap primário.
  A init GNM (`f_0x1a0980`) recebe esse mesmo buffer como memória de vídeo e sobrescreve o
  cabeçalho do heap (confirmado por watchpoint: `0xc0de1111 -> 0` antes de `f_0x238020`,
  chamada em `0x1a0f21`). Depois o `free` original (`f_0x18cd20`) gira no spinlock desse heap.
- **Próximo passo recomendado:** remover as inicializações manuais de memória do `main.c` e os
  alocadores HLE do Gemini (`f_0x18dab0`, `f_0x18ecf0`, `f_0x18e990`, `f_0x18f4b0`,
  `f_0x18cf60`, `f_0x18dc60`, `f_0x213f50`, `f_0x2140b0`…), deixando a inicialização real de
  memória do motor rodar sobre HLE de `sceKernelAllocateDirectMemory`/`MapDirectMemory`/
  `MapFlexibleMemory` (que já retornam memória do host).
- Pendências conhecidas: AVX não implementado no recompilador (`VPADDQ`, `VEXTRACTF128`,
  `VPINSRW`, `VUCOMISD`); `scePthreadCreate` marca threads como concluídas sem executá-las;
  idioma retorna japonês (`R_LANG_JA`).

## Fluxo de trabalho

```bash
# gerar funções faltantes a partir do log (+ callees)
.venv-nx/bin/python scripts/add_cluster_auto.py --name clusterN [RVA ...]
# auditorias
.venv-nx/bin/python scripts/audit_functions.py            # truncadas
.venv-nx/bin/python scripts/fix_jump_tables.py --dry-run  # jump tables
.venv-nx/bin/python scripts/fix_self_dispatch.py --dry-run
# build + teste no Eden (log em .logs/gow3.log)
podman run --rm --security-opt label=disable -v "$PWD:/w" -w /w/switch docker.io/devkitpro/devkita64:latest make -j$(nproc)
AUTO_BUILD=0 TIMEOUT_SEC=60 ./scripts/test_with_eden.sh <disco de trabalho>/gow3_extracted/Eden.AppImage
```

---

# Parte 2 (mesma data): memória real, GNM headless, AVX completo e recompilação total

## Memória
- O heap falso de 1 GB e as gravações manuais de globais do motor foram removidos do `main.c`.
- `f_0xa0` é o `user_malloc_init` do jogo; ele termina em `f_0x15cdc0` → `f_0x18d1d0`, a init de
  memória real do motor. O `main.c` agora chama `x64_call(&ctx, 0x15cdc0)` antes do `_start`
  (o mspace da libc não é necessário porque `malloc` é HLE).
- Alocador HLE (`guest_heap_alloc/free/realloc` em `x64ctx.c`): memória do host com cabeçalho
  validado (antes era um *bump allocator* sem `free`). Também `sceKernelMapNamedFlexibleMemory`
  e `sceKernelMunmap`.

## GPU: GnmDriver headless (`switch/source/hle_gnm.c`)
- Processador PM4 que executa só os efeitos de memória (IB, EventWriteEop, ReleaseMem, WriteData,
  DmaData, ZPASS), eventos EOP/flip para `sceKernelWaitEqueue`, e os geradores de pacotes do
  GnmDriver com os tamanhos do shadPS4. Renderização (deko3d) ainda não existe.

## Recompilador
- Novo módulo SIMD (`tools/x64recomp/simd.py` + `switch/include/x64simd.h`): todos os 126
  mnemônicos vetoriais do jogo, larguras 128/256, zeragem VEX, tamanhos exatos de memória.
- Bugs corrigidos: SETcc (SETNS/SETS/SETP… viravam 0), JRCXZ, SHL/SHR/SAR (máscara de contagem),
  ADC/SBB (CF/OF, imediato, memória), IMUL (flags, forma de 1 operando), MUL/DIV/IDIV (8/16 bits,
  memória), CMOV 32 bits (zera metade alta), CWDE/CDQ, CMPXCHG/XADD (flags + atômicos reais),
  ANDN, RCL/RCR, ROL/ROR, BSWAP, LEAVE, LOOPcc.
- **Teste diferencial** `tools/x64recomp/tests/difftest.py`: executa cada forma de instrução do
  jogo na CPU real e compara com o C gerado: **435/435 formas idênticas**.
- Fronteiras exatas de função via `.eh_frame` (`tools/x64recomp/ehframe.py`, 7629 funções).
- **Recompilação completa**: `scripts/recompile_all.py` gera `switch/source/game/` (7926 funções,
  219 jump tables, tabela de despacho própria). Os fontes antigos e scripts do Gemini estão em
  `.backup/` e `scripts/legacy_gemini/`.

## Sobre o SpartanPort / AVX
O SpartanPort (projeto-pai deste diretório) reescreve apenas MOVBE/BMI1/LZCNT para CPUs antigas
e ainda exige AVX; não há emulação de AVX lá para reaproveitar. O AVX foi implementado no
recompilador (acima).

## Estado e próximos passos
- Execução no Eden sem RVAs não mapeados, sem desbalanço de pilha e sem instruções faltantes.
  O jogo carrega R_FX.WAD e espera leituras assíncronas do FIOS que nunca completam.
- **Próximo passo (arquitetural):** fazer como o port de PC — recompilar os módulos `libc.prx`
  (0x1b50000) e `libSceFios2.prx` (0x1c30000) que já estão na imagem e fazer HLE apenas do
  `libkernel` (arquivos/AIO, threads, mutex, semáforos, equeue), portando `src/runtime_*.c`.
  Hoje todos os imports vão para stubs escritos à mão (vários com nomes trocados).
- Depois: threads reais (há atômicos corretos agora), e renderização GNM → deko3d.

---

# Parte 3: primeiro crash no Switch real

- Crash no hardware: `[CRASH] ... pc_elf=0x875f3c far=0x0` → `f_0x23f350`, RVA 0x23f5d6,
  `dec dword [rdi]` com rdi=0. O endereço 0x23f5d6 fica no meio de `cmp ecx,-1` (0x23f5d4):
  o detector de jump tables não achou o limite da tabela (`cmp r12d,4` + `mov eax,r12d`), leu
  entradas da tabela vizinha e criou um alvo falso; o C traduzido emitiu instruções sobrepostas e a
  execução caiu na falsa. O Eden mascarava porque ignora o acesso inválido no modo "Auto".
- Correções: limite da tabela com aliases de registrador (todos os tamanhos) e busca na função
  inteira; base da tabela via cópia de registrador; todo alvo precisa ser início de instrução real
  (decodificação linear); salvaguarda de fall-through (`goto` explícito quando a próxima instrução
  emitida não é a sequência real); atômicos só em endereços alinhados (AArch64 falha nos
  desalinhados). Resultado: 242 jump tables, 0 sobreposições.
- `switch/source/crash_handler.c` registra exceções no log (e commita o SD na hora);
  `scripts/symbolize_crash.sh` traduz o relatório para função/linha.
- O teste do Eden agora grava em `.logs/gow3_eden.log` (não sobrescreve logs do Switch).

---

# Parte 4: segundo crash no Switch (áudio)

- Log `.logs/gow3_switch2.log`: o jogo avançou (DEPENDENCYGRAPH, brb/áudio) e travou com
  `far=0x8` em `f_0x24a600` depois de "Audio output: 0 channels" / "DRIVER ERROR".
  Causa: nenhuma função de libSceAudioOut tinha HLE.
- `switch/source/hle_audio.c`: AudioOut portado do `src/runtime_audio.c` do PC (portas,
  GetPortState estéreo, volume, Output cadenciado; ainda sem som real). Resultado no Eden:
  "2 channels", `brb_Initialize(): OK`.
- Build estrito para o Eden: `make STRICT=1` gera `gow3_switch_strict.nro`; todo acesso de
  memória do código traduzido passa por `X64_ADDR`, que registra `[NULL ACCESS] RVA ...`
  (o Eden ignora acesso nulo em qualquer configuração de precisão — testado com a sonda
  `sdmc:/switch/gow3/probe_nullderef`). `test_with_eden.sh` usa o build estrito se existir.

## Próximo passo (não iniciado no código)
1. Threads reais: `brb_StartSession(): s_pvOutMains 10 sec wait TIME-OUT!` (thread de áudio)
   e o carregador de assets dependem delas. Plano: uma thread do Switch por thread do jogo
   (X64Ctx + pilha própria), trava global (GIL) com troca em chamadas bloqueantes e preempção
   periódica em x64_dispatch; mutex/cond/sema/rwlock/once/keys com a semântica de
   `src/runtime_thread.c`, `runtime_mutex.c`, `runtime_sema.c`, `runtime_rwlock.c`.
   Imports sem HLE: ver tabela gerada por imports.tsv (scePthread*, sceKernel*Sema, Usleep...).
2. TLS: o jogo usa `%fs:0` (TCB, TLS estático abaixo dela, PT_TLS memsz 0x2740) e
   `__tls_get_addr` (import 76, sem HLE). O recompilador **ignora o prefixo fs:** em
   `raw_addr_expr` (só trata memory_base==FS) — somar `ctx->fs_base` quando
   `ins.segment_prefix == Register.FS` e criar TCB/TLS por thread.
3. FIOS assíncrono / módulos libc e Fios2 (ver Parte 2).

# Parte 5 (2026-10-21): tela preta do log 3 — corrupção de memória e travamento

Sintoma (`.logs/gow3_switch3.log` e Eden): sem crash, tela preta, e no Eden o jogo parava de
despachar por volta de 30–60 s. Causas encontradas e corrigidas, em ordem:

1. **`rep movsl` traduzido como nada.** No iced-x86 a cópia de string de dword chama `MOVSD`,
   o mesmo mnemônico do SSE `movsd`; o handler SSE antigo (`recompiler.py`) devolvia zero linhas.
   23 locais, entre eles o que copia as definições de nós de cena (id/pai) do arquivo: com os
   campos zerados, dois nós viravam pai um do outro, a recursão 0x17a920↔0x182640 era infinita e
   a pilha da thread principal (8 MB, logo após a imagem) transbordava **para dentro da imagem**,
   sobrescrevendo globais (ex.: a fila em 0x14c6850 com o contador de frame 0x1145).
   Corrigido; `movs` com e sem `rep`, todas as larguras, sobreposição e DF=1 como no hardware.
   Varredura do C gerado: nenhuma outra instrução traduzida como vazia.
2. **GS sem base.** O `boot-linked.bin` (preparado pelas ferramentas do PC) acessa o TCB por
   `gs:` (117 locais); só `fs_base` era preenchido. Agora `gs_base = fs_base = TCB` por thread.
3. **libc:** `_FSin(x, qoff)` é seno com qoff=0 e **cosseno com qoff=1** (213 chamadas com 1) —
   o HLE sempre devolvia seno. `_FLog(x, base)` (0 ln, 1 log10, -1 log2). `modff`, `exp2f`,
   `ldexpf`, `_FSinh`, `_Stod`, `_Stoul`, `strtok`, `fgets`, `sscanf`, `strerror` retornavam 0.
   `sprintf/snprintf/vsnprintf/printf/fprintf` reescritos com leitura correta de argumentos
   System V (GPR, XMM, pilha e `va_list` x86-64) — validado contra o `vsnprintf` real.
   Arquivo: `switch/source/hle_libc.c` (por NID, tem precedência sobre a cadeia por índice).
4. **Serviços do PC compilados no Switch** (`switch/source/pcrt/`): `src/runtime_services.c`,
   `runtime_content.c`, `runtime_savedata.c` sem mudanças, via ponte genérica que chama a função
   C com os registradores do guest (`pcrt_bridge.c`): UserService, SystemService (idioma inglês),
   NP/Trophy/WebApi, diálogos, SaveData (em `sdmc:/switch/gow3/user/savedata`), PlayGo,
   AppContent, Sysmodule — 70 imports. Funções "Get" que antes retornavam 0 sem escrever a saída.
5. Equeue: eventos de usuário (`sceKernelAddUserEvent/Trigger/Delete`, `GetEventId/UserData`).
6. `scePad*` com a HID do Switch (`hle_pad.c`, mapeamento por posição: B=Cross, A=Circle).
7. SIMD: `VSHUFPD`, `VBLENDVPD`, `VSTMXCSR/VLDMXCSR` (157/157 formas SIMD batem com a CPU).

Ferramentas novas (build `STRICT=1`): detector de pilha guest/host quase esgotada (`[STACK]`),
checagem de registradores callee-saved após cada função, `[NULL ACCESS]` com registradores da
thread atual (uma linha por local), watchdog mostra a thread guest em execução.
`GOW3_NRO=<nro> scripts/test_with_eden.sh` testa outro build.

Resultado no Eden (120 s, release e estrito): sem acesso nulo, sem travamento, 18 threads
(WorkerThread0–4, my_decode_thread...), ~965 cargas de WAD (Kratos, armas, UI), save
`USERDATA` montado, ~4400 flips. A tela continua preta porque a GPU ainda é headless.

## Próximos passos
1. Áudio: `sceAjm*` (ATRAC9 — `third_party/LibAtrac9` está vazio; MP3 via libmpg123 do
   devkitPro) e saída real no `hle_audio.c` (audren/audout).
2. Vídeo: `sceVideodec*` (ffmpeg do devkitPro existe em portlibs; H.264 1080p em software é
   pesado no A57 — avaliar nvdec ou pular cutscenes).
3. Renderização: GNM → deko3d.

## Parte 6 (2026-10-21) — log do console nº 4

- Crash no hardware (`[CRASH] Other far=0x1`) em `discmap_on_hdd` (hle_file.c): o HLE de
  `sceDiscMapIsRequestOnHDD` escrevia 1 no endereço em `r8`, mas o ponteiro de resultado é o 4º
  argumento (`rcx`); `r8` continha lixo (=1 no console). O Eden ignora o acesso, o Switch não.
- Correção: removidos os HLE de DiscMap; `libSceDiscMap` agora é servido pelo runtime de PC
  (`src/runtime_services.c`), que devolve `0x81100004` (sem bitmap) sem escrever nada — mesmo
  comportamento do port de PC jogável.

## Parte 7 (2026-10-21) — log do console nº 5

- O DiscMap corrigido passou; o jogo chegou ao R_PERM.WAD (~13 s, 300 flips) e o log parou sem
  `[CRASH]`, sem `[ALLOC]` e com o watchdog também mudo (processo encerrado sem relatório).
  No Eden o mesmo ponto passa (memória: 2,7 GB vivos de 3,28 GB, igual ao modo título do Lite).
- Build de diagnóstico:
  - crash handler grava/commita registradores e RVAs antes de ler estado do guest, e só lê
    memória mapeada (`svcQueryMemory`) — uma segunda falha dentro do handler matava o processo
    antes de qualquer escrita no SD;
  - `diagAbortWithResult` (abort do newlib/libnx) sobrescrito: registra `[FATAL]` + resultado;
  - deko3d com callback de debug (`[DEKO3D ERRO]`) em vez do abort padrão;
  - watchdog sem limite de tempo (linha curta a cada 30 s após 1 min), memória do processo e
    commit do SD a cada dump;
  - leituras de arquivo >= 4 MB registradas.

## Parte 8 (2026-10-21) — log do console nº 6

- `[FATAL] diagAbortWithResult(0x767)`: módulo 359 = deko3d, descrição 3 = `DkResult_OutOfMemory`,
  chamado de `dk::detail::RaiseError`. O command buffer recebia 64 KB uma única vez e cada flip
  anexava comandos (bind/viewport/clear) sem nunca reciclar: ~230 bytes/frame esgotam 64 KB em
  ~283 frames — exatamente o `flips=283` do watchdog. Por isso o jogo morria em ~13 s no console;
  o Eden roda com `no_deko3d` e nunca chegava a esse caminho.
- Correção (gpu_deko3d.c): memória de comandos em fatias por frame em voo; em
  `deko3d_begin_frame` espera a fence da fatia, `dkCmdBufClear` + `dkCmdBufAddMemory`; após o
  submit, `dkQueueSignalFence` (padrão CCmdMemRing dos exemplos do deko3d).
- Obs.: memória total no console em modo título = 3189 MB (Eden 3285 MB); o jogo usa ~2,64 GB.

## Parte 9 (2026-10-21) — log do console nº 7

- Correção do deko3d confirmada: 300 s+ sem crash, 18 threads (WorkerThread0–4, som, troféus),
  memória estável (3185/3189 MB).
- Desempenho: ~2100 flips no 1º minuto, depois só ~2 flips/s. Após 60 s o log tinha ~35 mil
  linhas de stubs do Ajm (idx 272/268), cada uma com `fflush` no SD (~145 gravações/s).
- Correção: log de stubs por import (3 primeiras chamadas + contagem em potências de 2 a partir
  de 1024). Log do Eden em 150 s caiu de ~50 mil para ~2 mil linhas.
- Obs.: mesmo no Eden o laço do jogo após o carregamento fica em ~14 flips/s; investigar
  (Ajm stubs em loop de polling? custo do escalonador cooperativo?).

## Parte 10 (2026-10-21) — log do console nº 8 e desempenho

- Log 8: 240 s sem crash; ~4,7 flips/s no laço do jogo (antes ~2), memória estável.
- Profiler por amostragem (x64ctx.c, thread no núcleo 2): a cada 1 ms pausa a thread principal
  (`svcSetThreadActivity` + `svcGetThreadContext3`) e registra o PC do host; relatório `[PERFIL]`
  a cada 30 s com a fatia de cada thread guest e os PCs mais quentes (mapear com addr2line).
  Resultado no Eden: 0% ocioso; WorkerThread0–4 ≈ 65%, brbDriver 18%, main 13%; quente o laço
  de `f_0x1e08c0` (job das workers), `x64_dispatch` (~14%) e `xv_fcmp`.
- Otimizações (Eden, flips/30 s no laço: 426 → 590, +39%; NRO 14,1 → 11,6 MB):
  1. Eliminação de flags mortas no recompilador (scripts/add_cluster_auto.py): liveness das
     flags (iced `rflags_read/modified`) sobre o CFG da função; saltos indiretos/para fora mantêm
     tudo vivo, call/ret encerram (ABI). Atribuições ~125 mil → 2–7 mil por flag (ZF 52 mil).
  2. `x64_dispatch` com caminho rápido (cache direto de 8192 entradas + chamada) para código do
     jogo/Fios; imports, HLE e depuração ficam em `x64_dispatch_slow`.
  3. `xv_fcmp` sem testes de NaN separados (equivalência verificada nos 32 predicados).
- Próximo grande ganho: guest threads em vários núcleos (hoje tudo roda em 1 núcleo, em
  corrotinas); exige atomics corretos (`lock`-prefixed) e sincronização real.

## Parte 11 (2026-10-21) — log do console nº 9

- 330 s+ sem erro; laço do jogo a ~5,7 flips/s (log 8: 4,7). Perfil no hardware:
  - carregamento: thread principal 56% em `svcWaitSynchronization` (deko3d esperando vsync em
    `dkQueueAcquireImage`), 19% em I/O e 17% em `svcSleepThread` (pacing do AudioOut);
  - laço: computação espalhada; WorkerThreads ~70%, brbDriver ~15%.
- Esperas que bloqueavam a thread do host (= todas as threads guest):
  1. `hle_audio.c`: o pacing de `sceAudioOutOutput` usava `svcSleepThread`; agora
     `hle_thread_wait` (as outras corrotinas rodam durante a espera).
  2. Apresentação deko3d movida para uma thread própria do host (núcleo 1,
     `deko3d_present_async`, pedidos coalescidos via UEvent) — o flip não espera mais o vsync
     na thread do jogo. Não testável no Eden (roda com `no_deko3d`).
  3. Flips concluídos no próximo vblank de 60 Hz (fila em `hle_gnm.c`), não na hora: sem isso,
     com as esperas acima removidas, a tela de carregamento girava a ~600 flips/s.

## Parte 12 (2026-10-21) — log do console nº 10

- Sem `[DEKO3D ERRO]`/`[FATAL]`: a thread de apresentação funciona no hardware.
- Carregamento ~3x mais rápido: R_PERM.WAD antes de t=3 s (log 9: ~9–12 s); WorkerThreads
  em ~15–18 s (log 9: ~42–45 s).
- Laço do jogo inalterado: ~5,7 flips/s, 0% ocioso, WorkerThreads ~70%, brbDriver ~15%,
  main ~9% — limite de CPU de um núcleo só. Próximo: threads guest em vários núcleos.

## Parte 13 (2026-10-21) — threads guest em 3 núcleos

- Recompilador: `lock add/sub/inc/dec/and/or/xor` em memória viram `__atomic_fetch_*`; `xchg`
  com memória vira `__atomic_exchange_n`; `cmpxchg16b` usa `x64_cas128` (ldaxp/stlxp); barreira
  completa (`__atomic_thread_fence`) após cada operação travada (o x86 garante isso; ARMv8.0 sem
  LSE não). Contagem no binário: 169 lock cmpxchg, 137 lock xadd, 48 xchg mem, 68 lock inc/dec/
  add/sub, 8 cmpxchg16b, 11 mfence.
- hle_thread.c reescrito: 3 threads do host (núcleos 0–2) executam as corrotinas guest de uma
  fila global. "Trava HLE" recursiva: tudo que não é código recompilado (imports, escalonador,
  objetos de sincronização) roda sob ela; ao trocar de corrotina a trava passa para o laço do
  host (`switch_out` salva a profundidade por thread guest). Host atual via TLS lido por função
  `noipa` (a corrotina pode migrar de núcleo). Thread guest "main" fixa no host 0.
- Imports sem a trava (54): mem*/str*/matemática/malloc da libc, TLS, self, specific, errno,
  TSC/relógio, setters de shader GNM e mutex lock/trylock/unlock (CAS sem contenção; com
  contenção usa contador de waiters + trava, padrão Dekker com seq_cst).
- Cache do dispatch guarda ponteiro único por slot (sem leitura rasgada entre núcleos).
- Profiler amostra os 3 hosts; watchdog lista os imports mais chamados a cada 30 s.
- Eden: laço do jogo 600 → ~1500 flips/30 s (2,5x); strict 0 acessos nulos em 200 s.
- `sdmc:/switch/gow3/single_core` volta ao modo de um núcleo (segurança).
- Risco conhecido: o x86 tem ordem de memória forte (TSO) e o ARM não. Operações travadas
  têm barreira, mas stores/loads comuns usados como publicação sem lock podem reordenar. O
  Eden roda em host x86 e não revela isso; só o console.

## Parte 14 (2026-10-21) — log do console nº 11 (3 núcleos no hardware)

- Sem crash/travamento em ~170 s; mesmos marcos (19 threads, 1277 WADs, WorkerThreads em ~15 s).
- Laço do jogo: ~460 flips/30 s ≈ 15 fps (log 10, um núcleo: 172/30 s ≈ 5,7 fps) → 2,7x.
- Perfil: 7% ocioso; WorkerThreads ~65%, brbDriver ~15%, main ~9%; espera pela trava HLE <1%.
- Carregamento: 25% em `svcArbitrateLock` + 12% em I/O — a leitura de arquivos acontece com a
  trava HLE presa. Próximo: soltar a trava durante leituras longas.

## Parte 15 (2026-10-21) — carregamento e início dos gráficos

- Leituras (`sceKernelRead/Pread`) soltam a trava HLE (`hle_unlock_all`/`hle_relock`); mutex por
  arquivo mantém seek+read atômicos. `wake_all` acorda um host ocioso por thread que ficou
  pronta (antes acordava todos, que disputavam a trava à toa). Eden: laço ~1550 flips/30 s.
- Gráficos: plano e marcos em `docs/switch/GRAFICOS.md` (OpenGL via switch-mesa, shaders
  GCN → SPIR-V → GLSL). G1 feito: captura de shaders (`gpu_capture.c`, arquivo `dump_shaders`).

## Parte 16 (2026-10-21) — log 12 + gltest; G2 e G3

- gltest no console: mesmo GL 4.3 core / Mesa 20.1 / NV120 do Eden. Log 12: WorkerThreads em
  ~12 s (antes ~15 s), espera pela trava no carregamento 25% → 15%.
- G2 e G3 concluídos (ver GRAFICOS.md): thread de GPU OpenGL, fila de GPU assíncrona com PM4,
  fences e eventos, rastreamento de registradores e draws por frame. gpu_deko3d.c removido.

## Parte 17 (2026-10-22) — log 13 e marco G4

- Log 13 (console, 540 s): OpenGL 4.3/NV120 na thread de GPU, 3 núcleos, draws iguais ao Eden,
  ~500 flips/30 s (≈16,7 fps).
- G4 concluído (ver GRAFICOS.md): recompilador de shaders do shadPS4 + SPIRV-Cross rodando no
  Switch; 123/123 shaders do jogo traduzidos para GLSL e compilados pelo Mesa no Eden.

## Parte 18 (2026-10-22) — log 14 e início do G5

- Log 14: crash por estouro de pilha da thread de GPU (64 KB) no printf após traduzir shaders;
  pilha agora 4 MB.
- G5 iniciado (renderizador OpenGL, ver GRAFICOS.md). No Eden só o estado é acompanhado
  (`no_render`): o emulador não executa o código de SSBO do nouveau e congela.

## Parte 19 (2026-10-22) — log 15 (primeiro desenho no console)

- Crash no link (Mesa `lower_ubo_reference`) e `bad_alloc` na tradução: corrupção causada pela
  recriação de render targets a cada troca de formato (ver GRAFICOS.md). Corrigido com texture
  views; no Eden (que reproduz o crash) 62 programas e 1,7 milhão de draws sem erro.
- Erros GL 0x501: viewport com altura negativa — tratado via clip origin.
- G5b: atributos de vértice. Imagem final ainda preta (faltam texturas, G5c).

## Parte 20 (2026-10-22) — log 16

- Crash em `u_default_buffer_subdata` → `memcpy` com destino NULL+offset: o Mesa não conseguiu
  mapear um buffer em uso pela GPU (glBufferSubData de até 8 MB por atributo por draw + órfãos
  de 16 MB). Agora: ring persistente de 64 MB (`glBufferStorage` + `glMapBufferRange`
  persistente/coerente, 4 regiões com fences) e upload só da faixa de vértices que o draw
  alcança (contagem ou maior índice). Índices e PushData no mesmo ring.
- `bad_alloc` em traduções de VS (programas 51+ no console): sem alocação gigante registrada;
  os throws do boost.container agora registram o chamador (`switch_boost_throw.cpp`).
- Eden com desenho: ~44 fps no laço, 1,87 mi de draws, sem erros.

## Parte 21 (2026-10-22) — log 17: falta de memória

- Morte silenciosa no link do programa 38 (o par last_vs/last_ps linka isolado). Instrumentação
  (`--wrap=__cxa_throw`, `new` que reporta falhas, callbacks do boost.container) mostrou no
  Eden `malloc(1507336)` falhando no pool de instruções do recompilador: **heap esgotado**.
  A sonda antiga ("maior bloco livre 1024 MB") era enganosa; a medida real (mallinfo.fordblks +
  espaço até `fake_heap_end`) caía de 360 MB para 20 MB no programa 64 (Eden). O console tem
  96 MB a menos (3189 vs 3285 MB) e falhava antes. Os crashes "aleatórios" dentro do Mesa
  (link, buffer map) eram o driver sem memória.
- Render targets a 0,5× (540p para 1080p): 123 → 31 MB; `PushData::scene_size` faz os shaders
  converterem gl_FragCoord para coordenadas nativas (suporte já existente no fork do shadPS4).
  `full_res` no SD volta ao nativo. Ring de upload 48 MB (32 + 16 de guarda). Eden: 143 MB
  livres no programa 64.
- Também: placeholders 1x1 em toda unidade de textura usada (sampler sem textura é UB na GPU),
  `stderr` → `sdmc:/switch/gow3/stderr.log` (mensagens do Mesa/nouveau), contexto robusto
  pedido (o EGL do switch-mesa recusa).

## Parte 22 (2026-10-22) — log 18: estável, imagem preta

- Console: 570 s sem falhas, 62 programas, 1,5 mi de draws, heap livre mínimo 54 MB (alvos a 0,5×).
- Frames (show_busiest) pretos. Diagnóstico: query de oclusão por frame, FBO incompleto no log,
  flags `no_depth`, `test_quad` (triângulo vermelho no alvo mostrado), `magenta_ps` (troca todos
  os PS). No Eden: triângulo de teste + draws do jogo em magenta aparecem → apresentação, FBOs e
  rasterização funcionam; o preto vem da saída dos PS, que leem texturas e recebiam placeholders
  pretos. Placeholders agora brancos (até o G5c). No Eden a query de oclusão sempre retorna 0.

## Parte 23 (2026-10-22) — log 19 e G5c: texturas

- Log 19 (placeholders brancos): telas de carregamento brancas no console — o pipeline inteiro
  (shaders, alvos, apresentação) funciona no hardware; a oclusão conta 151 mil–1 mi de amostras.
  O gameplay seguia preto porque a composição final depende de texturas reais.
- `switch/gpulib/shim/gow3_texture.cpp`: T# → textura GL. Layout dos mips como
  `ImageInfo::UpdateSize`, detiling na CPU (port do `tiling.comp`: micro e macro tiled, linear
  alinhado), formatos incl. BC1–BC7 enviados comprimidos, swizzle do T# via
  `GL_TEXTURE_SWIZZLE_RGBA`. Só um mip reduzido é carregado (lado máx. 256, `tex_max_dim` no SD),
  orçamento de 32 MB com descarte LRU, no máx. 48 carregamentos por frame.
- S# → sampler object (wrap, filtros, mip, comparação de profundidade, borda); texturas inteiras
  com filtro nearest.
- Render-to-texture: T# cujo endereço é um alvo de render usa a própria textura do alvo (nunca o
  alvo em uso no draw). `no_textures` no SD volta aos placeholders.
- Log de frame ganhou: texturas carregadas/residentes/MB, alvos amostrados, não suportadas.
- Eden: 6600 frames sem falhas, 88 texturas (6 MB), alvos amostrados ~13 mil/300 frames.

## Parte 24 (2026-10-22) — log 20 (pasta first_logo_of_game): logos com textura, invertidos

- Texturas funcionam no console: logos "Sony Computer Entertainment presents" e "Santa Monica
  Studio" corretos (detiling e BC ok), porém de cabeça para baixo.
- Causa: convenção de origem. As posições do shadPS4 seguem o Vulkan (y = -1 na primeira linha
  da memória), que no GL é a origem LOWER_LEFT; a troca estava invertida (UPPER_LEFT para altura
  positiva). Agora: altura positiva → LOWER_LEFT com winding invertido; altura negativa →
  UPPER_LEFT. `flip_winding` no SD inverte a face frontal se o culling sumir com geometria.
- Após ~170 s (menu: UI_frame.gnf, SHELL_AMB) os flips pararam; heap livre caiu a 41 MB
  (~1 MB por programa GL). Teste com `tex_max_dim` 128: crash no compilador do Mesa
  (`ir_expression::accept`, far=0x18) com 74 MB livres. Medidas: shaders desanexados antes de
  apagar (o IR compilado é liberado já), GLSL descartado após o link, orçamento de texturas
  dinâmico (mantém 40 MB do heap livre, entre 2 e 32 MB).
- Watchdog agora mostra heap livre e estado da thread de GPU (submit/ocioso + etapa do renderer:
  draw/textura/link/present, fila, itens). Log de frame mostra a última textura não suportada
  (no Eden: RGBA8 MSAA 2D, tipo 0x0e).

## Parte 25 (2026-10-22) — log 21: logos na orientação certa, menu branco

- Orientação corrigida (confirmada no console). Sem travamento: 390 s+, heap livre estável em
  85 MB (antes caía a 41 MB) — liberar shaders após o link resolveu.
- Depois dos logos, o menu (cena 3D, ~220 draws/frame) aparecia branco: a composição final lê
  alvos multisample (T# tipo Color2DMsaa, RGBA8) e esses viravam placeholder branco (~85 mil
  binds "não suportados"). Correção: `AmdGpu::no_msaa = true` no init do renderer (modo do
  shadPS4 vendorizado, gow3_msaa.h): shaders amostram MSAA como 2D e o bind cai no próprio alvo.
- Eden: não suportadas caíram de ~115 mil para ~3 mil (restante: plano de stencil 8 bits MSAA).

## Parte 26 (2026-10-22) — log 22: menu preto

- Com no_msaa o menu passou de branco a preto (com e sem flip_winding). O alvo final recebe
  ~42 draws/frame e 832 mil amostras aprovadas: os passes rodam, mas o que leem está preto.
- Diagnóstico novo: `dump_targets` no SD salva todos os alvos de render (metade do tamanho,
  profundidade normalizada) em `rt_<frame>_<n>.ppm` nos frames 1200, 2400 e 3600, com uma linha
  por alvo no log (draws no frame, média e máximo por canal). Verificado no Eden (54 PPMs).

## Parte 27 (2026-10-22) — log 23 (pasta second): dumps dos alvos, clears do PS4

- Dumps (frame 2400): todos os depth buffers com valor 0 (min = max = 0); alvos de cena sRGB
  (0x8C43, 33–34 draws) pretos; imagem final creme uniforme (0,993 0,993 0,942).
- Causa: o renderer não fazia os clears do PS4. Profundidade: draws com
  DB_RENDER_CONTROL.depth_clear_enable (o DB grava DB_DEPTH_CLEAR) ou HTILE marcado limpo;
  cor: fast clear via CMASK + passe EliminateFastClear. Sem eles o depth ficava em 0 e a
  geometria falhava no teste de profundidade.
- Port da lógica do shadPS4 (vk_rasterizer FilterDraw/BeginRendering, texture_cache metas):
  mapa de metadados CMASK/HTILE, marcados limpos por DMA_DATA fill (gpu_on_fill) ou por dispatch
  cujo user data aponta um V# no metadado; no draw seguinte glClearBuffer com a cor de
  CB_COLOR_CLEAR_WORD0/1 (port de ColorBufferClearValue) ou DB_DEPTH_CLEAR. Passes
  EliminateFastClear/FmaskDecompress não desenham; Resolve vira blit CB0→CB1; draw só de clear de
  profundidade não desenha.
- Eden: 5 HTILE registrados, ~3 clears de profundidade por frame aplicados (todos por
  depth_clear_enable; nenhum fill/dispatch de metadado no menu).
- SpartanPort 2.7 (#813): spinlock das WorkerThread (sem pause/yield) faminto em CPUs de 4 threads;
  baixaram a prioridade delas. No Switch o perfil mostra as 5 WorkerThread com ~14% cada
  (~70% das amostras) — investigar depois (o endereço do PC não corresponde ao nosso eboot).

## Parte 28 (2026-10-22) — log 24 (pasta third): geometria aparece, imagem final creme

- Com os clears de profundidade os depth buffers têm geometria (rochas, personagem) e o alvo de
  cena mostra o céu; o usuário viu um frame do personagem no console.
- Rastreamento por draw (`dump_targets`: frames 1199/2399/3599 no log, com alvo, profundidade,
  blend, shaders e cada textura ligada; amostras por draw só no console). Analisado no Eden.
- Causa do creme: o último passe (correção de cor com LUT 3D 32³) lê e escreve o mesmo alvo (o
  buffer de vídeo onde a cena é desenhada). Eu bloqueava a leitura (laço de feedback no GL) e
  ligava o placeholder branco → LUT(1,1,1) = (0,993 0,993 0,942), o creme. Agora o alvo é copiado
  (glCopyImageSubData) para uma textura temporária e a cópia é lida. A comparação "alvo em uso"
  passou a ser por endereço (alvos ligados como view de outro formato escapavam).

## Parte 29 (2026-10-22) — log 25 (pasta fourth): cena do menu aparece, escura

- Frame 1500 no console: rochas, céu com raios e parte do personagem — frame completo até a LUT.
- Trace do frame 1200 com amostras por draw: a cadeia de exposição automática (luminância
  960x540 → 320x270 → 40x45 → 8x9 → alvo de adaptação 64x32) termina num draw com 0 amostras:
  com todos os alvos a 0,5× um viewport de 1 px vira 0,5 px e não cobre nenhum centro de pixel;
  a exposição não é atualizada e a cena fica escura.
- Correção: escala por alvo (`Target::scale`): só alvos com lado ≥ 960 px guest ficam a 0,5×;
  viewport e PushData::scene_size usam a escala dos alvos do draw (`g_draw_scale`).
- "A tela diminui ao apertar teclas": provável efeito do `show_busiest` (passa a mostrar outro
  alvo quando o menu muda); próximos testes sem ele.

## Parte 30 (2026-10-22) — log 26 (pasta fifth): cena no quarto superior esquerdo

- O alvo de adaptação agora recebe 1 amostra (escala 1 para alvos pequenos), mas a cena seguiu
  escura e, nos frames 1500/3000, ocupando só o quarto superior esquerdo. No log 25 o frame 1200
  já tinha o mesmo (dump: alvo de cena cb1 e buffers de vídeo com conteúdo só no quarto), e o
  1500 não. No Eden (frame 2400) todos os viewports são 1920x1080 cheios.
- Hipótese: resolução dinâmica do jogo (cai para 960x540 quando a GPU atrasa, desenhando no canto
  dos alvos de 1920x1080) — a passada que amplia lê o T# com tamanho 960x540, e o renderer liga
  a textura inteira do alvo. Trace agora registra viewport, tesouras e escala de cada draw;
  log de botões do controle ([PAD] botoes ...).

## Parte 31 (2026-10-22) — log 27 (pasta sixth): viewports cheios, texelFetch nativo

- Console: viewports todos 1920x1080 cheios (não é resolução dinâmica). Controle chega ao jogo
  ([PAD] botoes 0x400/0x100/0x200/0x2000...).
- GLSL extraído no Eden (`dump_glsl` → sdmc:/switch/gow3/glsl/pNNN_{vs,ps}.glsl): o resolve da
  cena (programa 6) faz `texelFetch(tex, ivec2(coordenada nativa))` num alvo guardado a 0,5× —
  lia só o quarto superior esquerdo. 154 `textureSize` nos shaders também devolviam o tamanho
  reduzido.
- Correção: reescrita do GLSL (`ScaleTexelFetches`): `texelFetch` recebe `gow3_sc(coord, unidade)`
  e `textureSize` vira `gow3_ss(...)`, com `uniform vec2 gow3_tex_scale[32]` (tamanho guardado /
  tamanho guest por unidade: escala do alvo, ou mip reduzido da textura) definido a cada draw.
  62 programas, 0 falhas no Eden.
- Sem `show_busiest` a tela ficava vazia: a apresentação recortava o alvo pelo tamanho de
  RegisterBuffers, lido errado (32x14). Agora usa o alvo inteiro.

## Parte 32 (2026-10-22) — log 28 (pasta seventh): cena em tela cheia; áudio e vídeo

- Console: cena do menu em tela cheia (texelFetch escalado funcionou), ainda escura e com uma
  faixa preta à direita. Botões chegam ao jogo, mas ele não reage.
- Causa: o jogo estava preso na abertura. Ajm (ATRAC9) e Videodec (H.264) eram stubs: o vídeo da
  abertura (thread my_decode_thread, sceVideodecDecode milhares de vezes) nunca produzia quadros.
- Ajm e Videodec agora vêm do runtime de PC (`src/runtime_ajm.c`, `src/runtime_videodec.c`,
  `src/runtime_mp3.c`) via pcrt (`pcrt_ajm.c`, `pcrt_media.c`), com LibAtrac9
  (third_party/LibAtrac9, clonado) e switch-ffmpeg 7.1 (-lavcodec -lswscale -lswresample
  -lavutil -ldav1d -lz). A ponte pcrt passa até 10 argumentos (sceAjmBatchJobRunBufferRa).
- Eden com `auto_press` (debug: aperta Options/Cross a cada 3 s após 60 s): o jogo sai do menu e
  carrega a primeira fase (POS050-CSGAIA10CLIMBMTOLY-INTRO, R_GRUNT03, R_POSHORSE00). Sem o
  decodificador (`no_video`) ele não sai do menu.
- Memória: alocações vivas do jogo sobem ~60 MB com áudio funcionando; o decodificador H.264 usa
  ~45–70 MB; o FFmpeg soma ~12 MB de código. No Eden o heap livre cai a ~35 MB; o console tem
  ~95 MB a menos. Watchdog agora lista a memória mantida por import do runtime de PC.

## Parte 33 (2026-10-23) — log 29 (pasta eighth): 0,5 fps; memória sob demanda; som

- Console a ~0,5 fps: o diagnóstico de memória por import chamava `mallinfo()` (percorre o heap
  inteiro sob o lock do malloc) duas vezes por chamada da Ajm — 29% do tempo em
  `__malloc_update_mallinfo` e 48% em `svcArbitrateLock`. Removido; o orçamento de texturas
  consulta o heap uma vez por segundo, mínimo 12 MB, margem 24 MB.
- Som: `hle_audio.c` era só um temporizador. Agora a primeira porta main/BGM toca pelo audout
  (16 bits estéreo 48 kHz, downmix de 8 canais, 6 buffers).
- Texturas: recarregadas quando o conteúdo do guest muda (hash de 256 palavras por frame — quadros
  de vídeo, dados que chegam depois); linhas lineares copiadas com memcpy; falta de memória ao
  carregar vira placeholder (bad_alloc capturado) em vez de derrubar o jogo.
- Memória: o jogo mapeia 1426 MB + 128 MB de memória direta (pool da GPU); só ~560 MB recebem
  dados. `lazy_mem.c`: faixa de 1600 MB da região de stack reservada no início do processo
  (antes das threads); mapeamentos diretos ≥ 64 MB recebem só endereço, e 2 MB de heap são
  mapeados (svcMapMemory) no primeiro acesso. A falta de página entra em
  `__wrap___libnx_exception_entry` (lazy_mem_entry.s, -Wl,--wrap), que salva x9–x18/q-regs,
  mapeia e retoma com svcReturnFromException(0); outras exceções seguem para o relatório de
  crash da libnx. Leituras de arquivo (k_read/k_pread/Fios) comprometem o intervalo antes (IPC
  não gera falta). `no_lazy_mem` no SD desliga. Eden: heap livre 38 → 1359 MB, mas o Eden não
  gera faltas (0 tratadas) — o caminho de exceção só é validado no console.

## Parte 34 (2026-10-23) — log 30 (pasta ninth): morte silenciosa na memória sob demanda

- O log termina logo após os MapDirect de 1426/128 MB, sem [CRASH]: o processo morreu dentro do
  tratamento da primeira falta. Causa provável: o kernel entra no tratador de exceção numa pilha
  pequena (a libnx empilha só 112 bytes nela) e a entrada nova empilhava 624 → segunda exceção.
- Correção: a entrada troca imediatamente para uma pilha própria de 64 KB (o kernel trata uma
  exceção de usuário por vez no processo) e volta à pilha do kernel antes de
  svcReturnFromException / do encadeamento para a libnx.
- Diagnóstico: autoteste no início (2 MB reservados sob demanda e escritos) e registro das 8
  primeiras faltas (recebida / mapeada / não mapeada, esr, far, pc, sp).

## Parte 35 (2026-10-23) — log 31 (pasta tenth): faixa sob demanda não reservada

- No log 31 `lazy_mem_init` não conseguiu a faixa ("faixa 0 MB"): virtmemFindStack escolhe
  posições aleatórias e uma faixa de 1600 MB numa região de 2048 MB com pilhas no meio quase
  nunca cabe. O jogo rodou no modo antigo (heap livre 23 MB), menu visível e escuro, ~17 fps,
  WorkerThreads ~45% do perfil; som tocando mas diferente do Eden (provável falta de dados a 17 fps).
- Agora a faixa vem do maior trecho livre da região de stack, encontrado com svcQueryMemory
  (alinhado a 2 MB, deixa 32 MB para pilhas); log mostra região e faixa.

## Parte 36 (2026-10-23) — log 32 (pasta eleventh): faltas tratadas no hardware

- Autoteste no console: falta recebida (desc 0x101, ESR 0x92000046 — data abort, escrita) em
  far = início da faixa, chunk mapeado, retomada; leitura confirmada. A entrada de exceção com
  pilha própria funciona no Switch.
- O bloco de 1426 MB não foi sob demanda porque `no_lazy_mem` ficou no SD (heap livre 21 MB);
  jogo estável 870 s no menu (raios, chuva), sem sair dele. A flag virou `lazy_mem_off`.

## Parte 37 (2026-10-23) — log 33 (pasta twelfth): faixa pequena demais

- Maior trecho livre da região de stack: 1286 MB (pilha da thread principal sorteada a ~728 MB do
  início da região) — não cabe o pool de 1426 MB; além disso nenhuma mensagem de reserva saiu,
  sinal de execução com a flag antiga. O log agora traz build, estado da flag, blocos ocupados
  da região de stack e se há system resource (svcMapPhysicalMemory na região alias de 64 GB).

## Parte 38 (2026-10-23) — log 34 (pasta thirteenth): o jogo começa e trava

- Botão aceito no menu → o jogo carregou a primeira fase (POS050 Gaia, R_GRUNT03,
  R_POSHORSE00), 448 draws/frame; depois áudio e vídeo pararam (~125 s), sem crash.
- Memória: sem system resource (svcMapPhysicalMemory indisponível). Pilha principal a +615 MB:
  trecho livre depois dela de 1432 MB, mas a margem de 32 MB deixou 1398 MB e o pool de 1426 MB
  caiu no heap (40 MB livres) — provável causa do travamento. O pool de 128 MB foi sob demanda
  (faltas tratadas). Agora a margem só existe se não houver outro trecho livre ≥ 64 MB, e o
  autoteste usa o topo da faixa.
- 4 programas falham na tradução: QuadBroadcast/Shuffle/ShuffleXor não existem no GLSL do
  Mesa 20.1 (SPIRV-Cross só aceita em semântica Vulkan) — emular com derivadas finas depois.

## Parte 39 (2026-10-23) — log 35 (pasta fourteenth): pilha principal no meio de novo

- Pilha principal a +842 MB: maior trecho 1202 MB, pool de 1426 MB no heap (52 MB livres). O
  jogo voltou a carregar a fase e travou como no log 34.
- Tentativa de sair da região de stack: transfer memory do próprio heap mapeada de volta no
  próprio processo (região ASLR, sem limite de tamanho) — o kernel recusa o mapeamento (0xFA01,
  estado inválido, ao menos no Eden). O teste roda na inicialização e escolhe o mecanismo
  sozinho; o log mostra os códigos.
- Diagnóstico para mover a pilha principal: o bloco é MappedMemory (svcMapMemory); procura no
  espaço de endereços uma origem candidata (mesmo tamanho, sem permissão). No Eden: nenhuma (a
  pilha é do kernel). Se o console mostrar uma origem única, a execução pode passar para uma
  thread nova no fim da região e a pilha antiga ser desmapeada.

## Parte 40 (2026-10-23) — log 36 (pasta fifteenth): pilha principal fixa; arenas sob demanda

- Console: transfer memory própria recusada (0xFA01) e a pilha principal não tem origem no
  espaço de endereços (não dá para movê-la). Pool de 1426 MB no heap → crash em `_free_r`
  (far 0xfffffffc) durante o vídeo da abertura, provável falha de memória no decodificador.
- `lazy_mem.c` reescrito: todos os trechos livres da região de stack (cada um menos 32 MB para
  pilhas) viram faixas; a menor faixa que comporta o pool de 1426 MB guarda o começo para ele;
  as outras reservas vão para a faixa com menos espaço que as comporta.
- `guest_heap_alloc` ≥ 128 MB também sob demanda (cabeçalho no fim da primeira página, `raw = 0`,
  nunca liberado): o motor aloca uma arena de 1090 MB no início. Em qualquer posição da pilha
  principal ao menos ~1 GB fica sob demanda (pool ou arena). Eden: heap livre 1362 MB, jogo
  chega à fase com auto_press.

## Parte 41 (2026-10-23) — log 37 (pasta sixteenth): memória resolvida, o jogo entra na fase

- Pilha principal a +1699 MB: faixas de 1666 e 314 MB; pool de 1426 MB sob demanda (a arena de
  1090 MB não coube e ficou no heap). Heap livre 1247 MB (antes ~40). Vídeo da abertura tocou;
  um botão pulou para o menu; a fase carregou (POS-SNOWYBATTLEAMBIENCE, música POS050).
  596 MB do pool comprometidos após 150 s (299 faltas tratadas).
- Crash em gow3_render_dispatch: a heurística de fast clear lia "tabelas de V#" através de
  valores do user data do compute que não eram ponteiros (far 0x20077fac). Removida a leitura
  indireta (nenhum clear veio por dispatch em nenhum log).
- Pendências vistas: áudio da abertura continua por cima do menu após pular; a fase aparece quase
  preta ("só pontos") — compute dispatches não executados, 4 programas com QuadBroadcast/Shuffle.

## Parte 42 — log 38 (pasta seventeenth): shaders da fase e leitura segura de buffers

- Log 38: o jogo ficou ~4 min na fase (193 programas). A tela escura vinha em boa parte de 4–5 shaders de pixel
  que falhavam na tradução ("This subgroup operation is only supported in Vulkan semantics"): 70.086 draws
  pulados como "sem programa". Eles usam DS_SWIZZLE (QuadBroadcast/Shuffle/ShuffleXor).
- Correção (gpu/shadps4/shader_recompiler/backend/spirv/emit_spirv_warp.cpp): no estágio de pixel, as operações
  de quad são emuladas com derivadas finas (dFdxFine/dFdyFine). A lane no quad vem da paridade de gl_FragCoord, e o
  valor de 32 bits é lido em duas metades de 16 bits para manter a conta em float exata. O shader declara
  DerivativeControl em vez das capacidades de subgrupo. No Eden: 87 programas, 0 falhas (antes eram 3 falhas).
- Crash do log 38: memcpy em UploadShared (vertex buffer) lendo 0x3d2abee6, endereço não mapeado vindo de um V#.
  GuestReadable passou a consultar o kernel (gow3_guest_readable em lazy_mem.c: svcQueryMemory com cache de 8
  blocos; reservas sob demanda contam como legíveis), e confere o tamanho inteiro. Isso vale para vertex/index
  buffers, buffers de shader e texturas.
- Áudio da abertura por cima do menu: close() de arquivos .XVAG agora aparece no log, para ver se o jogo fecha o
  stream OPENINGCREDITS ao pular.
- Pendências vistas: textura 8 bits com tiling de depth (provável stencil, 0x09010001) falha. O renderer não tem
  stencil (nem teste, nem amostragem). Compilar ~190 programas trava o jogo por dezenas de segundos ao carregar
  área nova (cache de programas no SD é candidato).

## Parte 43 — log 39 (pasta eighteenth): jump tables, depth EQUAL e log de botões

- Crash: "RVA 0x25a60c nao mapeado" e depois falha. O switch em f_0x25a4d0 (jmp 0x25a523) tem 10 entradas
  (`cmp ecx,9; jbe tabela`), mas tools/x64recomp/jumptables.py só conhecia `cmp; ja` e pegou um `cmp ecx,8; ja`
  vizinho (9 entradas). Agora o detector aceita ja/jae/jbe/jb e só usa um limite cujo caminho chega à carga da
  tabela. recompile_all.py regenerou o jogo: 3 tabelas mudaram, f_0x25a4d0 (+1), f_0xe1810 (2→5 entradas, código
  novo) e uma do Fios2 (39→38, a entrada extra caía na própria instrução cmp). Backup em
  .backup/game_before_jt_fix_1023.
- Tela escura na fase: o passe de material (alvo 0x3646ff0000) usa depth EQUAL contra o pré-passe; 54 de 98 draws
  passavam 0 amostras. Correções: gl_Position marcado invariant (spirv_emit_context.cpp) e EQUAL→LEQUAL quando o
  draw não escreve profundidade (gow3_render.cpp).
- Botões: o log mostrava só as 40 primeiras mudanças, o que deu a impressão de input morto. Agora, depois delas,
  registra uma mudança a cada 5 s.
- Áudio: OPENINGCREDITS.XVAG (fd 6) nunca é fechado depois de pular; MENU_LOOP e SHELL_AMB fecham normalmente.
- Log novo: "[GPU] formatos de programa binario" (Eden: 0). Diz se dá para fazer cache de programas no SD.

## Parte 44 — log 40 (pasta nineteenth): término sem relatório, dumps fora da gameplay

- O log termina sem [CRASH]/[FATAL]. A última linha é um flip normal (t≈250 s, heap livre ~437 MB). abort() e
  __assert_func da newlib (usados pelo Mesa) não eram capturados: agora crash_handler.c os redefine e grava
  "[FATAL] abort()" / "[FATAL] assert(...)" com lr_elf antes de svcBreak.
- Console: GL_NUM_PROGRAM_BINARY_FORMATS = 0, então não há cache de programas do driver.
- Cada programa gravava last_vs/last_ps.glsl no SD e abria sdmc:/.../dump_glsl. Agora isso só acontece com
  dump_glsl (flag lida uma vez). O log passou a ter tempos: "PS traduzido (… N ms)", "compilados em N ms",
  "programa pronto em N ms". No Eden a média é 245 ms por programa (máx. 906).
- dump_targets: em vez dos frames fixos 1200/2400/3600, depois de cada marco salva o primeiro frame com 300+ draws
  (traça o frame seguinte a um frame pesado; se não aparecer nenhum, salva um 1800 frames depois do marco).
- Perfil: 17% em svcArbitrateLock (contenção de mutex), brbDriver 26%.

## Parte 45 — log 41 (pasta twntieth): tempos de shader e draws sem pixels

- O jogo rodou 510 s sem crash. Dumps em gameplay (frames 1577/2400/3600, com 393–780 draws). stderr.log vazio.
- Tempo por programa no console: média de 470 ms (mediana 549, máx. 1339) = tradução 69 + compilação GLSL 121 +
  link ~280 (backend do Mesa). Um cache só da tradução salvaria ~15%; o que resolve é compilar em segundo plano
  (contexto GL compartilhado numa thread). Esse é o próximo passo de desempenho.
- Escuridão: no frame 2400, os draws com depth 0x33f5530000 (1024x576) dão 0 amostras em 177 de 201. Por VS, é
  tudo ou nada: 0x…9b0400 (81/81), 0x…9d2400 (30/30), 0x…9ba400 (21/21), 0x…9bf800 (18/18), justamente os
  programas com operações de quad. O PS (p071 no Eden) não tem discard nem alpha-to-coverage. O depth
  0x33f5530000 termina o frame todo em 1.0, embora o draw 61 (cópia de profundidade, ALWAYS + escrita) passe
  518400 amostras.
- Trace ampliado: atributos de vértice (formato, stride, endereço, bytes, FORMATO/ILEGIVEL/SEM-ENDERECO), cull,
  max_v e vertex offset por draw.

## Parte 46 — log 42 (pasta twentyfirst): espaço de clip, depth clamp e variantes de programa

- Espaço de clip: todos os draws usam ClipSpace::MinusWToW (z de -w a w), com viewport z 0.5+0.5. O renderer
  sempre configurava glClipControl(..., ZERO_TO_ONE) e o tradutor não convertia o Z
  (emulate_depth_negative_one_to_one = false). Resultado: depth gravado = zn em vez de 0.5·zn+0.5, o que quebra
  qualquer passe que reconstrói posição/fog a partir do depth, e recorte de Z<0. Agora SetClipOrigin recebe o modo de
  profundidade (NEGATIVE_ONE_TO_ONE para MinusWToW).
- Depth clamp: GL_DEPTH_CLAMP quando !clipper_control.ZclipEnable() (62 draws por frame), como o depthClampEnable
  do shadPS4.
- Variantes de programa (como StageSpecialization do shadPS4): o tradutor embute no shader o swizzle/tipo dos
  atributos de vértice e o formato dos buffers formatados do primeiro draw. Specialization() faz o hash desses
  campos. Um draw com valores diferentes ganha uma variante (ProgramKey.spec), no máximo 8 por programa. No Eden
  surgiram 5 variantes, justamente nos programas que desenhavam parcialmente no console.
- Trace: buffers de cada estágio (endereço, tamanho, ZERADO, 4 primeiras palavras), z do viewport, zclip, espaço de
  clip, valor da limpeza de depth, RASTER-KILL.
- Os draws de 6 vértices que nunca desenham (VS …9b0400 etc.) são sprites com blend de alfa e buffer de ossos nulo;
  ficam para depois, se continuarem sem pixels.

## Parte 47 — log 43 (.logs/twentysecond): fase carregada, compilação de shaders em segundo plano

- Menu visível (azulado) e navegável. "Novo jogo" funcionou: cutscene OPENINGINT (vídeo, 15 draws por frame, ainda
  preta) e depois a fase POS050 (escalada da Gaia). O stream OPENINGCREDITS.XVAG agora fecha ao entrar na fase.
- Depth da cena com valores reais (min 0.01, antes tudo 1.0): a correção do clip space funcionou. A cor da cena
  continua muito escura (média ~3/255), mas a geometria (pedras, silhueta) aparece nos alvos.
- Bloqueio: 109 programas novos na fase, ~840 ms cada na thread de GPU → ~90 s de jogo parado (t=420–510 s: 10 frames).
- Compilação em segundo plano:
  - O EGL do switch-mesa cria contextos sempre sem compartilhamento (`switch_create_context` passa shared = NULL)
    e não tem pbuffer. Solução: segundo contexto (EGL_NO_SURFACE) + `_mesa_share_state(ctx, ctx_principal)`.
  - Thread de compilação no núcleo 2, prioridade 0x2B, pilha de 4 MB (`compile_main` em gpu_gl.c →
    `gow3_render_compile_loop`). A thread de GPU traduz e enfileira o GLSL; o draw é pulado até o programa ficar
    pronto (`Ready()`), aí as consultas pós-link são feitas na thread de GPU.
  - Mesa compilado sem disk cache e sem formatos de program binary: não há como guardar programas entre execuções.
  - Flag `no_async_shaders` volta ao modo antigo. Log "primeiro draw do programa N: X ms" mede compilação que o
    driver deixa para o primeiro draw.
  - Eden: 0 erros GL, 0 falhas, fila de até 44 programas nas rajadas, jogo segue rodando.

## Parte 48 — log 44 (.logs/twentythird): crash no nouveau com compilação assíncrona

- Crash `InstructionAbort` com lr em `nouveau_fence_trigger_work`: um ponteiro de callback de fence estava corrompido. Aconteceu perto do menu, logo depois de vários programas ficarem prontos na thread de compilação.
- Causa: a thread de compilação chamava `glFinish()` depois de cada link. O flush/fence do contexto de compilação mexe em `screen->fence`, e no switch-mesa 20.1 essa lista não tem lock (o Mesa novo tem `fence.lock`). As duas threads corromperam a lista.
- Correção: o `glFinish` foi removido, porque o link é síncrono. Regra: a thread de compilação nunca pode submeter nada à GPU (nada de flush, finish ou upload).
- Eden: 92 programas, 0 erros, sem crash, flips 7130.

## Parte 49: log 45 (.logs/twentyfourth, com e sem no_async_shaders) e cache de shaders

- Nenhum crash nos dois modos. Os dois chegaram à fase POS050.
- Async: compilação GL de ~754 ms em média, contra 385 ms no modo síncrono (a thread no núcleo 2 disputa a CPU com o jogo).
- A tradução (shadPS4 → GLSL) custava em média 297 ms (até 1,5 s, 71 s no total) e rodava na thread de GPU.
- Nova divisão do trabalho:
  - **Tradução fora da thread de GPU:** o job carrega uma cópia dos registradores (`AmdGpu::Regs`). A thread de compilação faz tradução + build (`PrepareProgram` + `BuildGl`). A thread de GPU só pega o resultado em `Settled()`, com `Rebind()` dos `user_data` para os registradores vivos.
  - **Cache de shaders** em `sdmc:/switch/gow3/shader_cache.bin`: o GLSL final de cada programa, chaveado por hash FNV (vs+gs+ps). No início, a thread de compilação recompila o cache inteiro antes do jogo pedir. Um job cujo GLSL bate pega o programa pronto e só paga a tradução.
  - **Formato e manutenção do cache:** registros 'S' (fontes) e 'T' (uso em uma execução). A cada início o arquivo é compactado e perde os programas sem uso nas últimas 3 execuções. A flag `no_shader_cache` desliga o cache.
- Prioridade baixa (0x2E) para a pré-compilação travou a thread no Eden (fila parada em 45). Ficou fixa em 0x2B.
- Eden, execução 4: 99 programas pré-compilados em 23 s, 47 de 103 vieram do cache.
- Parte dos programas não bate entre execuções: o mesmo shader às vezes é traduzido com os atributos de vértice como constantes, quando o descritor ainda não era válido no primeiro draw. Com algumas execuções o cache acumula as duas formas.

## Parte 50: log 46 (.logs/twentyfifth): abort no MapNumberConversion

- `abort()` causado por `UNREACHABLE_MSG("data_fmt = 4")` em `MapNumberConversion` (SnormNz com um formato de dado fora de 8/16 bits, ou seja, um descritor que o jogo ainda não escreveu). A chamada passou por `Buffer::GetNumberConversion() noexcept`: a exceção dentro de função `noexcept` vira `std::terminate`, e um try/catch externo não adianta.
- Antes, o jogo não chegava nesse caminho por acaso de timing. Com a tradução assíncrona, a especialização roda sobre descritores de outros momentos.
- Correções no shadPS4 (gpu/shadps4):
  - `MapNumberConversion`: o default de SnormNz agora devolve `None`.
  - `CompMapping` com swizzle inválido devolve 0.
  - `Sampler` com anisotropia inválida devolve 1.0.
- O job da thread de compilação também tem try/catch em volta de `PrepareProgram`.
- Eden: 300 s sem crash, 137 programas pré-compilados em 27 s, 61 de 126 vindos do cache.

## Parte 51: log 47 (.logs/twentysixth)

- Execução 1: chegou à gameplay (a fase com 3000-5400 draws por frame, 336 programas, dano em inimigos), mas a tela ficou preta. Os dumps de alvos eram dos frames 1597, 2520 e 4516, todos antes da gameplay.
- Execução 2: travou na tela vermelha. O cache tinha 384 programas e a pré-compilação no núcleo 2 (prioridade 0x2B) parava a thread guest principal até terminar. Na execução 1 isso também aconteceu, só que por 20 s (t=3..20 s, SEM DESPACHOS).
- Correções:
  - **Núcleo 3:** a thread de compilação vai para o núcleo 3 quando a máscara do processo permite (`svcGetInfo CoreMask`; Eden: 0xf). No núcleo 2, cada build antecipado é seguido de uma pausa igual ao seu tempo (`wait_for` no cv, que um job de draw interrompe).
  - **Menos pré-compilação:** só entram os programas usados na última execução; os outros ficam no arquivo.
  - **Dumps na gameplay:** `dump_targets` ganhou as marcas 4800 e 5400, que esperam um frame com 1500+ draws.

## Parte 52: Ghidra no eboot

- Ghidra 12.1.4 (sha256 conferido).
- Uma cópia relocada do `out/eboot.elf` para análise: ET_EXEC no lugar de 0xfe10 e 13278 relocações relativas/locais aplicadas em base 0. Sem isso as vtables aparecem zeradas.
- Pós-processamento (classe com vtable 0x3f2980):
  - Construtor `FUN_00160e50`: carrega `bloom.fx` (9 técnicas) e `HDRLuminance.fx` (5) do `WAD_R_FX`.
  - Update `FUN_00161c90`: copia os parâmetros de tone mapping para globais em 0x46adf0..0x46ae18.
  - Render `FUN_00161e40`, em ordem:
    1. Brightpass, com `local_b8 = (1/(w-b), -b/(w-b), 1)`, onde b e w são o preto e o branco adaptados (0x3cd774/0x3cd778).
    2. Downsamples e blurs gaussianos (pesos de `exp(-2/σ²)` e `exp(-0.5/σ²)`, σ = param+0x3ac).
    3. Três somas com blend por cor constante: fatores 0x13 = ConstantAlpha e 0xd = ConstantColor, com a cor = param+0x390..0x39c × 255.
    4. Composição final com duas texturas.
  - Todos os passes desenham um triângulo de tela cheia ((-1,3),(-1,-1),(3,-1)) com 3 vértices inline: 0x3c bytes (stride 20) ou 0x54 bytes no passe final (stride 28).
- Hipótese descartada: o blend com cor constante já é suportado (`BlendFactorGl` + `glBlendColor`).

## Parte 53: cruzamento dos passes de pós-processamento (Eden, frame 16243) e LUT 3D

- O trace dos frames traçados agora cobre o começo (150 draws) e o fim (os últimos 500, contados pelo frame anterior). As marcas de gameplay (4800/5400) esperam um frame com 1500+ draws, sem o limite de +1800 frames, e assim o Eden chega à fase passando pelo vídeo.
- Fim do frame no Eden, comparado com o decompilado:
  - **3275–3279, HDRLuminance:** 1920×1080 → 960×540 R32F → 320×270 → 40×45 → 8×9 → 1×1 (fxFinalLumMaxDownsample8x9).
  - **3280–3293, bloom (FUN_00161e40):** brightpass, blurs em 480/240/120 e somas com blend (19,13) e, na cena, (19,1).
  - **3300, ColorCorrection (FUN_00166090):** `saida = LUT3D(cor*0.96875 + 0.015625).bgr`, com uma LUT de 32×32×32 RGBA8 linear (tile 8, tipo 10).
  - **3301:** fade.
- **Bug encontrado:** a tradução na thread de compilação lia os descritores (T#/V#) da memória do jogo segundos depois do draw, quando já pertenciam a outro draw. Isso gerava variantes erradas, como o ColorCorrection traduzido com `sampler2D` (só R e G) ou atributos de vértice como constantes. Depois de 8 variantes, a primeira, errada, era usada. Log 48: 168 variantes em 425 programas.
- **Correção:**
  - Variantes (key.spec != 0) são traduzidas na thread de GPU, com os descritores do próprio draw, e só o GL vai para a thread de compilação (`CompileJob` com as fontes prontas).
  - Acima de 16 variantes, o draw é pulado.
  - Eden: LUT carregada como 32×32×32, variante `sampler3D` presente.
- **Debug:** com `dump_targets`, as 4 primeiras texturas 3D são salvas como `tex3d_<addr>.ppm` (fatias lado a lado), junto com o T# cru no log.

## Parte 54: log 49 (até a Gaia), bug de `call [rsp+X]` no recompilador e program binaries do Mesa

- **Log 49 (`.logs/twentyeighth`):** 420 s, 3300 frames, até a fase da Gaia. O log termina sem `[CRASH]`, `abort()` ou mensagem do Mesa. Então não foi exceção de CPU no processo; o código de erro mostrado na tela é necessário.
- **Saltos inválidos ("dispatch espurio", 114 no log):** todos vinham de retornos em 0x2cf500, 0x2cfd0a e 0x2d00e0 (FUN_002ceac0/FUN_002cf6a0, sistema de partículas/efeitos).
  - **Causa:** o recompilador traduzia `call qword [rsp+0x88]` empilhando o retorno antes de ler o destino. Por isso lia [rsp+0x80], 8 bytes abaixo.
  - **Efeito:** quando o lixo não parecia código, o callback era pulado (rax=0); quando parecia um endereço válido, chamava a função errada em silêncio.
  - 23 sites no total, todos entre 0x2cc478 e 0x2d5e3d.
  - **Correção em `tools/x64recomp/recompiler.py`:**
    - `call` indireto lê o destino antes do push;
    - `push` lê o operando antes de decrementar (`push [rsp+X]`, `push rsp`);
    - `pop [rsp+X]` calcula o endereço depois de incrementar.
- **Fila de compilação no console:**
  - Mediana de 627 ms de GL por programa e 122 s de GL no total. Fila de até 60 s, com 52 programas esperando no frame 3016 (draws 920–943 sem programa).
  - O cache de fontes não ajuda no GL: até os programas "do cache" passam pelo front-end GLSL inteiro.
- **Program binaries:**
  - O switch-mesa 20.1.0-rc3 é compilado sem o disk cache, e o st só anuncia formato binário (`GL_NUM_PROGRAM_BINARY_FORMATS`) quando ele existe. Mesmo assim, `_mesa_get_program_binary`/`_mesa_program_binary` e a serialização TGSI estão no `libEGL.a`.
  - `gpu_gl.c` (`enable_program_binary`) liga `ctx->Const.NumProgramBinaryFormats = 1` nos dois contextos. Os offsets do `mtypes.h` da branch `switch-20.1.0-rc3` não batem com a biblioteca (no Eden, `Const` está 8 bytes adiante). Por isso os campos são localizados em tempo de execução:
    - o par de ponteiros de `ctx->Driver` é procurado na memória;
    - seis limites lidos com `glGetIntegerv` (UBO, SSBO, atomic) precisam estar no mesmo deslocamento.
  - Encontrado no Eden: Driver em 0x109c8 e Const +8. Offsets do header, para referência:
    - `NumProgramBinaryFormats` 0x11304;
    - `Driver.GetProgramBinaryDriverSHA1` 0x109c0;
    - `Driver.ProgramBinarySerializeDriverBlob` 0x109c8.
  - Os dois ponteiros são conferidos com `st_get_program_binary_driver_sha1`/`st_serialise_tgsi_program_binary` antes de qualquer escrita. O SHA1 do driver vira um valor fixo, porque o original fica sem inicializar sem o disk cache.
  - Renderer: `BuildCached` carrega `sdmc:/switch/gow3/bin/<hash das fontes>.bin` ou compila e salva. Vale para os jobs e para o build antecipado. Um binário recusado é apagado e recompilado.
  - O código nativo da nvc0 continua sendo gerado no primeiro draw (na thread de GPU), como antes. O binário pula só o front-end GLSL, que é onde estavam os ~600 ms.
  - Flag `no_program_binary` desliga.
- **Eden, duas execuções:** 352 binários (7,4 MB). Build antecipado de 164 programas em 10 s (antes 50–138 s), 0 falhas e 0 recusados, com a gameplay renderizando igual. Correção do `call [rsp+X]`: 0 "dispatch espurio" até o frame 17400.

## Parte 55: logs 50/51 (`.logs/twentyninth`): morte silenciosa no mesmo ponto

- **Program binaries no console:** funcionam. A segunda execução carregou 321 binários, com 0 recusados, e o build antecipado de 316 programas caiu de 318 s para 68 s. A gameplay chegou ao mesmo ponto em ~280 s, contra 450 s na primeira execução.
- **Morte determinística:** os logs 49, 50 e 51 terminam logo depois de abrir `POS050-NAVCLIMBMTOLY-UNTILLEFTHANDIMPACT.XVAG` (escalada na Gaia, antes do impacto da mão esquerda). Nenhum deles tem `[CRASH]`/`[FATAL]`, e nada foi gerado em `atmosphere/`. O Eden com `auto_press` não chega lá.
- **Caminhos de CPU descartados:**
  - exceção (`__libnx_exception_handler`);
  - `abort`/`assert`/`diagAbort`;
  - falha do `lazy_mem` (logaria "NAO mapeada").
  - O kernel serializa as exceções de usuário, então a pilha única do `lazy_mem` está certa.
- **Suspeitas restantes:** término externo (GPU/nvservices, sistema) ou bloqueio do handler no lock do `FILE` do log.
- **Diagnóstico novo** (`crash_handler.c`), pela API de FS direta, sem newlib `FILE`/malloc:
  - `sdmc:/switch/gow3/status.txt`, regravado a cada segundo pela thread do profiler, com: t, flips, memória, estado da GPU (`gpu_status`), a thread guest e o pc_elf de cada núcleo, e os últimos RVAs;
  - `sdmc:/switch/gow3/crash.txt`, onde exceção, abort e diagAbort são gravados antes do `fprintf`.

## Parte 56: log 52 (`.logs/thirtieth`): a GPU trava no trecho da Gaia

- **`status.txt`:** última atualização em t=511 s. GPU em `submit (render: draw)`; núcleo 0 em `main` (f_0x1a5e30), núcleo 1 em `WorkerThread3` (f_0x1fc7c0), núcleo 2 ocioso. É código normal: nenhum sinal de problema na CPU.
- **Pista decisiva:** os flips despencam antes da morte nos quatro logs. Log 52: 14135 → 14179 → 14224 → 14313 → 14375 (t=390..511 s, ~2 fps contra ~45 antes). Log 50: só 10 flips entre t=330 e 360. A GPU passa segundos por frame até o sistema encerrar o jogo com "ocorreu um erro", sem crash report.
- **Causa provável:** laços nos shaders com limite vindo de buffers do jogo (`_98 < _75`, `vs_buf88.data[164u] <= i`); são 157 estágios no cache do Eden. Um limite velho ou lixo vira bilhões de iterações.
- **Correção (`GuardLoops` em `gow3_render.cpp`):**
  - cada corpo de laço do SPIRV-Cross (`for (...)`/`while (...)`/`do` seguido de `{`) começa com `if (++gow3_loops > 4096) break;`;
  - `gow3_loops` é um contador global por invocação;
  - flag `no_loop_guard` desliga.
  - As fontes mudam, então o cache de shaders e os binários são refeitos uma vez.
- Eden: 454 laços com trava, 0 falhas de GL (a falha de tradução `CalculateBufferAddress` de um VS já existia no log 48).

## Parte 57: log 53 (`.logs/thirtyfirst`): Gaia passou; medição de desempenho

- **Resultado da trava de laços:** passou do `UNTILLEFTHANDIMPACT`, com 803 s de jogo, dois autosaves e nenhum erro. Confirma a hipótese do laço sem fim na GPU.
- **Desempenho:** ainda varia de ~2 a 28 fps. A CPU fica ociosa 28–39% nos 3 núcleos, e o `brbDriver` (thread de submissão do jogo) ocupa ~28%. O gargalo provável é a thread de GPU (o nosso renderer + Mesa) ou a própria GPU, mas faltava medição.
- **`[GPU TEMPO]` a cada 300 frames (gpu_gl.c):**
  - CPU da thread de GPU em submit (tradução, uploads, chamadas GL), em present (blit + eglSwapBuffers) e esperando o jogo;
  - tempo de GPU por frame, por `glQueryCounter(GL_TIMESTAMP)` lido 4 frames depois, sem bloquear.
  - No Eden o tempo de GPU sai ~0 (emulado).
- O profiler amostra a 100 Hz em vez de 1 kHz, porque cada amostra pausa os núcleos do jogo.
- **Arquitetura (Switch Lite):**
  - 3 núcleos A57 @1020 MHz para o processo (CoreMask 0x7);
  - GPU Maxwell GM20B de 256 núcleos @ até 384 MHz no portátil, ~0,2 TFLOPS contra 1,84 do PS4;
  - 4 GB LPDDR4X unificados, 25,6 GB/s contra 176 GB/s do PS4. Não existe VRAM separada: a GPU usa a mesma RAM do processo (3189 MB).

## Parte 58: log 54 (`.logs/thirtysecond`): números de desempenho e imagem

- **`[GPU TEMPO]` no console:**
  - menu/cutscenes: submit 7–25 ms, GPU 10–60 ms;
  - gameplay: submit 135–316 ms de CPU por frame, GPU 120–290 ms (delta de timestamps, que inclui a GPU ociosa esperando a CPU).
  - Cerca de 3–5 fps, com ~110 µs de CPU por draw e 2500–5600 draws por frame. A CPU da thread de GPU é o primeiro gargalo.
  - O heap livre cai para 167 MB na gameplay; vigiar.
- **Fases do draw** em `[GPU TEMPO]`: alvos, programa, estado, buffers, texturas, vértices, chamada GL (contador `cntvct_el0`).
- **Imagem (frame 4800):** a geometria está completa (depth com soldados e terreno). O buffer de cor da cena (915 draws, SRGB8_A8) sai escuro, com média ~0,03–0,06 e pontos azuis, e o 0x66034d0000 (78 draws) sai saturado em ciano/branco. O problema está na cadeia de iluminação diferida, não na geometria.
- **Log 55 (`.logs/thirtythird`):** InstructionAbort no primeiro draw, em `Ticks()`. `mrs cntvct_el0` não é permitido em EL0 no Horizon; o certo é `cntpct_el0`, como no `armGetSystemTick` da libnx. O "travamento do Eden" era o mesmo erro. Corrigido: o Eden roda e mostra as fases.

## Parte 59: log 56 (`.logs/thirtyfourth`): o gargalo é a preparação de vértices; cache de vértices/índices

- **Fases por frame na gameplay (console):** vértices 96–114 ms, chamada GL 17–31, buffers 10–14, programa 10–16, texturas 8–10, de um submit de 190–320 ms. O driver (Mesa) não é o gargalo principal; a nossa preparação de vértices é.
- **Causa:** cada atributo copiava para o ring todos os vértices que o draw alcança. Atributos intercalados de um mesmo buffer eram copiados uma vez cada, e tudo de novo a cada frame, mais a varredura dos índices.
- **Correção (`gow3_render.cpp`):**
  - **Agrupamento:** atributos com o mesmo stride e divisor, com bases a menos de um stride de distância, viram um upload só, cada um no seu offset.
  - **`CachedRangeFor`:** um buffer GL por faixa (endereço, bytes) a partir de 4 KB, revalidado por `SampleSum` (256 bytes iniciais + 64 palavras espalhadas + a última). Igual: nada é copiado. Diferente: novo `glBufferData`. Os índices guardam o maior índice, sem varredura por draw.
  - Orçamento de 48 MB; descarta faixas sem uso há 60 frames.
  - Flag `no_vertex_cache`.
- **Eden (gameplay):** 370 mil reusos contra 233 envios por 300 frames; 47 MB; 0 crashes e 0 erros de GL.
- **Próximos alvos:** "buffers" (`BindStageBuffers`, 10–20 ms) e o trecho do submit fora dos draws.

## Parte 60: log 57 (`.logs/thirtyfifth`): cache em um buffer só e escrita sRGB

- **Console com o cache por buffer:** vértices caíram para 25–57 ms, mas a chamada GL subiu para 260–290 ms por frame, e o orçamento lotou (50 mil "fora"). O custo por buffer object do nouveau em cada draw, com milhares de BOs, anulou o ganho.
- **Cache em anel:** um único buffer de 64 MB. Entradas novas sobrescrevem as mais antigas (`CacheAllocate`, mapa por offset), e as atualizações usam `glBufferSubData`, ordenado na GPU. Uma entrada usada pelo draw em preparo nunca é sobrescrita: `draw` serial; se colidir, a faixa vai para o ring. O offset do índice é copiado antes dos vértices.
- **Eden (gameplay):** ~100 mil reusos por 300 frames, chamada GL ~5 ms (contra ~15 com BOs separados), 0 "fora", 0 erros.
- **Imagem preta:**
  - Os frames do console saem 100% pretos. O buffer de tela (onde o jogo desenha partículas e HUD depois do pós) já sai com média 0,006.
  - **Causa encontrada:** `GL_FRAMEBUFFER_SRGB` nunca era ligado. Escritas em alvos sRGB (`Format8_8_8_8` + `Srgb`, os buffers principais da cena) eram gravadas sem codificar, e a leitura como textura decodificava: cada passagem aplicava a curva de gama de novo (0,5 → 0,21).
  - **Correção:** `glEnable(GL_FRAMEBUFFER_SRGB)` na inicialização, desligado só em volta dos blits (resolve e present), que copiam valores crus. Flag `no_srgb_writes` volta ao comportamento antigo.

## Parte 61: log 58 (`.logs/thirtysixth`): imagem aparece; cache sem glBufferSubData

- **sRGB:** a correção funcionou. Telas de interface (o "Power Up" do tutorial) aparecem corretas, e na gameplay o HUD, a neve, as rochas e o Kratos ficam visíveis, ainda escuros, com faixas vermelho/laranja e quadrados vermelhos/azuis. No menu inicial, o usuário vê uma "tela menor" duplicada no centro e azul fora dela; nenhum frame capturado mostra o menu.
- **Desempenho na gameplay:** vértices de novo ~112 ms com o cache em anel. O `glBufferSubData` num buffer que a GPU está usando espera a GPU.
- **Correção:**
  - O cache vira um buffer persistente e coerente (`glBufferStorage`), preenchido por `memcpy`.
  - Uma faixa nova só toma espaço de entradas sem uso há `CacheKeepFrames` (3) frames; se não houver, vai pelo ring de upload e a cabeça do anel pula a entrada recente.
  - Uma faixa reescrita pelo jogo vira `dynamic` e passa a ir sempre pelo ring de upload.
- **Eden:** ~114 mil reusos, ~670 envios e ~260 pelo ring por 300 frames; vértices ~5 ms; 0 erros.

## Parte 62: log 59 (`.logs/thirtyseventh`): menu renderizado; gargalos atuais

- **Fotos do usuário:** o menu inicial aparece (logo, Kratos, lâminas, cenário). Defeitos: névoa geral, lâminas em ciano saturado e um retângulo central mais escuro, provavelmente um passo de blur/bloom com escala errada.
- **Gameplay (com overclock):**
  - submit 160–195 ms: chamada GL 83–96, vértices 11–23 (eram ~112), buffers 7–14, programa 10–15, texturas 8–11;
  - GPU 100–186 ms.
  - Os dois gargalos restantes são o custo por draw do Mesa/nouveau (~36 µs) e a própria GPU.
- **`render_scale`** (`sdmc:/switch/gow3/render_scale`, número de 0,2 a 1,0): escala dos alvos de 960 px ou mais (padrão 0,5). Com 0,33 a cena de 1920×1080 vira 634×359 (verificado no Eden).
- **Pool de applets (~500 MB):** pertence ao pool de memória do sistema, com limites do kernel, e um aplicativo não consegue alocar dele. Também não é a memória que limita hoje.

## Parte 63: logs 60/61 (`.logs/thirtyeighth`): render_scale 0,5 contra 0,33

- **Gameplay, mesma área:**
  - escala 0,5: submit 166 ms, GPU 116 ms (chamada GL 80);
  - escala 0,33: submit 120–130 ms, GPU 94–105 ms (chamada GL 52–64).
- O "tempo de GPU" (delta de timestamps) nunca passa do submit: ele mede a linha do tempo da GPU, que espera a CPU. Ou seja, o limite real é a CPU da thread de GPU (driver + renderer). Com 2,2× menos pixels, o ganho foi só de 15–25%.
- **Conclusão:** a próxima alavanca grande é o custo por draw do driver (Mesa/nouveau, 25–80 ms/frame), o que aponta para o deko3d. A resolução fica como ajuste fino.

## Parte 64: deko3d, etapa 1 (prova de conceito)

Detalhes em `docs/switch/DEKO3D.md`.
- UAM compilado para o Switch como um objeto só (`out/uam_switch/gow3_uam.o`, exporta só `gow3_uam_compile`).
- Corrigidos dois usos de memória não inicializada no escalonador GM107 do UAM. Com isso, 865/865 módulos saem iguais ao `uam` de linha de comando, e o valgrind não acusa erros.
- `switch/deko_proto`: NRO de teste, `out/switch_release/switch/gow3/deko_proto.nro`.
- **Console:** UAM ok (80/80 estágios do jogo, mediana de 59 ms); deko3d a **0,15 µs por draw** (contra ~30 µs no GL), 3000 draws a 60 fps. Etapa 1 concluída.

## Parte 65: deko3d, etapa 2a (backend no renderer)

Detalhes em `docs/switch/DEKO3D.md`.
- `gow3_render_common` extraído do renderer GL; a regressão no Eden passou (gameplay, frame 17700).
- `gow3_render_dk.cpp` (~1700 linhas) é ativado por `sdmc:/switch/gow3/deko3d`. As texturas do jogo ainda são placeholders.
- **Correções de link:**
  - `u128` da libnx contra o do shadPS4: as chamadas da libnx foram isoladas em `gow3_dk_sys.cpp`;
  - grupos COMDAT do UAM descartavam as vtables do Mesa 20.1: o objeto é montado com `ld -r --force-group-allocation`.
- O Eden não roda deko3d (cai até com o exemplo oficial); o teste é só no console.
- **Log 62 (`.logs/fortieth`, primeiro teste do deko3d no console):**
  - inicializou (`[deko3d] pronto`); os programas 1 e 2 compilaram (UAM 95–129 ms);
  - depois de ~11 frames: `diagAbortWithResult(0x367)` = `dk::detail::RaiseError(DkResult_Fail)`. A libdeko3d de release aborta sem mensagem.
  - **Agora:**
    - link com `-ldeko3dd`, que reporta pelo `cbDebug`;
    - `QueueFailed()` checa `dkQueueIsInErrorState` no fim do frame e no present; com a fila em erro, nada mais é enviado, em vez de abortar;
    - flag `dk_debug`: cada draw é enviado e esperado, e o primeiro que deixa a fila em erro vai para o log (programa, VS/PS, primitiva, contagem, alvos).
- **Log 63 (`.logs/fortyfirst`, `dk_debug`):** 1259 frames no deko3d, com os logos visíveis (placeholders brancos). Então: falha de página da GPU, leitura em `0x6ca0000`, no draw 110 do frame 1259 (programa 78, triângulos indexados, 2217 índices).
  - Causa provável: SSBO lido fora dos limites. O GL rodava com contexto robusto; o UAM remove as verificações.
  - **`BoundStorageAccesses`:** todo `<buf>.data[i]` vira `data[gow3_bi(i, data.length())]` (68.698 acessos no cache). No PC, 1212/1212 estágios compilam no UAM com todas as adaptações. Flag `dk_no_bounds` desliga.
  - O `dk_debug` agora registra os endereços de GPU do draw (SSBOs, vértices, índices), as faixas de cada bloco de memória e o endereço de cada alvo.
- **Log 64 (`.logs/fortysecond`):** falha de página em `0x5bf800000`, frame 821, programa 26. O endereço fica fora de toda a memória alocada (buffers, alvos e código vão até ~`0x514…`), então foi um descritor de lixo.
  - **Causa:** `FindSamplerUnits` não reconhecia `sampler1D`/`isampler1D` (35 estágios no cache). Essas unidades ficavam sem bind, e a tabela de descritores não era inicializada além das entradas em uso.
  - **Correção:**
    - `SamplerKind::Tex1D` com placeholder 1D (no GL as unidades 1D continuam fora da lista, como antes);
    - as tabelas de imagem (4096) e sampler (512) são preenchidas com o placeholder 2D e o sampler padrão;
    - no início de cada frame, as 32 unidades de textura de VS, GS e PS são ligadas a descritores válidos.
- **Log 65 (`.logs/fortythird`):** erro 2-0007 no init: `dkCmdBufCopyBufferToImage`: "invalid overridden type" para o placeholder 1D (o motor de cópia não aceita 1D). Os placeholders agora vêm de memória zerada, e o 1D não é copiado (fica preto transparente).
- **Log 66 (`.logs/fortyfourth`):** falha de página em `0x53f62a000` (frame 871, programa 22), no mesmo draw do log 64: 1416 índices, SSBOs de 64/208/432/16 B e VBs de stride 28/20.
  - O `.length()` do UAM foi conferido: `RESQ` lê o tamanho do constbuf, então o limite dos SSBOs funciona e a origem deve ser outra.
  - **Novo:** o `dk_debug` registra as unidades de textura do draw (tipo/imagem/sampler) e as cópias de alvo; `dump_glsl` no modo deko3d grava as fontes do UAM (`glsl/dk_pNNN_{vs,gs,ps}.glsl`).
- **Log 67 (`.logs/fortyfifth`, `dump_glsl`):** mesmo draw (programa 24, 1416 índices), falha em `0x53ea1a000`, info 0x100 (antes 0x400 e 0xa02: cliente de textura/carga).
  - Descartados: SSBOs (o VS/PS do programa só usa índices limitados ou constantes), texturas (todas placeholder `i0`), scratch (1 shader em 136 usa 4,6 KB/warp, abaixo dos 16 KB), alvos recriados (nenhum).
  - **Lacuna encontrada:** `dkCmdBufBindVtxAttribState` só reescreve os estados passados, e passávamos até o maior atributo do fetch. Esse VS declara 8 entradas; as que o fetch não alimenta ficavam com o estado de draws anteriores (outro slot de buffer, talvez nunca ligado: base 0, como na falha `0x6ca0000` do log 63). **Agora os 32 estados são ligados a cada draw.**
  - **Flags de bisseção:** `dk_skip_ssbo` (todos os SSBOs = buffer zero de 16 B) e `dk_skip_textures` (só placeholders).
- **Log 68 (`.logs/fortysixth`, bisseção):**
  - normal: falha no mesmo draw;
  - `dk_skip_textures`: falha continua (outro draw de modelo com 4 SSBOs);
  - `dk_skip_ssbo`: essa falha some (até o frame 2398, que parou em "GPU rejected command list", a investigar).
  - **Leitura:** o código `info` da falha (0x100/0x400/0xa02) aponta para clientes T1 (textura/LDG) dos GPCs, ou seja, uma leitura de shader. Com SSBOs zerados a geometria colapsa e nenhum pixel roda, então a falha está na fase de pixels.
  - **Conferido:** o layout do constbuf do driver (UAM `resbase` VS 0x10, GS 0x4f0, PS 0x690, SSBOs em +0xa0) é igual ao do deko3d (`PerStageData` de 0x1a0); nenhum acesso `.data[` ficou sem limite (5.666).
  - **Novas flags:** `dk_ps_white` (PS só escreve branco), `dk_skip_ssbo_vs`, `dk_skip_ssbo_ps`, `dk_no_zcull`.
- **Log 69 (`.logs/fortyseventh`, bisseção A–D):**
  - A `dk_ps_white`: sem falha até o frame 17604 (gameplay, 1886 draws);
  - B `dk_skip_ssbo_ps`: falha;
  - C `dk_skip_ssbo_vs`: sem falha (geometria colapsa);
  - D `dk_no_zcull`: falha.
  - A culpa é do código do PS, não dos dados dos SSBOs nem do Zcull.
  - O endereço da falha depende do programa (22/23/24 → `0x53e…`–`0x53f8…`; 26/32 → `0x5bf7…`–`0x5bf8…`), não do descritor (sempre o placeholder `i0`): é um endereço calculado pelo shader.
  - **Novas flags:** `dk_ps_notex` (os `texture()` do PS viram constante; 1 de 67 PS deixa de compilar, a amostragem de sombra) e `dk_ps_nossbo` (as leituras de SSBO do PS viram zero).
  - O log mostra os endereços de GPU dos placeholders; o índice da imagem da swapchain é validado (suspeita do "GPU rejected command list" no 1º draw de um frame).
- **Log 70 (`.logs/fortyeighth`, E/F):** `dk_ps_notex` falha (frame 893) e `dk_ps_nossbo` falha (frame 1566); só o PS branco (sem nenhuma operação de memória) não falha. O programa 24 (log 67) falha com só `texture()` num placeholder 2D 1×1 e SSBO com índice constante.
  - **Suspeita:** imagens em blocos de memória pequenos (4 KB por placeholder/alvo), um uso fora do padrão do deko3d, que mapeia imagens em páginas grandes e com kinds extras.
  - **Mudança:** blocos de imagem arredondados para 128 KB; placeholders de 16×16 (antes 1×1).
- **Log 71 (`.logs/fortyninth`):** falha idêntica no mesmo draw e no mesmo endereço do log 66 (`0x53f692000`), mesmo com blocos de imagem de 128 KB. Os shaders (programa 23) são os mesmos do programa 24.
  - O TGSI do PS (UAM `-t`) é limpo: 12 `LOAD` de buffer, cada um com `RESQ`, 7 `TEX` 2D, 0 de scratch.
  - **Hipótese:** o shader lê do constbuf do driver os descritores de SSBO e os handles de textura do PS. Se isso estiver corrompido no momento do draw, `TEX` e `LDG` leem lixo, o que explica A (sem falha), B, E, F e skip_textures (com falha).
  - O comando por draw menos convencional do backend era o `dkCmdBufPushConstants`.
  - **Mudança:** por padrão, `PushData` e `Gow3Draw` vão para o anel de upload, e o UBO é religado a cada draw (`SetStageUbo`); `dk_push_constants` volta ao inline.
  - O `envydis` (disassembler Maxwell) seria útil, mas a compilação de código externo foi negada pelas permissões.
- **Log 72 (`.logs/fiftieth`):** com os UBOs por draw no anel (sem push constants), a falha continua no mesmo draw e no mesmo endereço `0x53f692000`. Os SSBOs mudaram de endereço (0x506ca8800 → 0x506cdda00), então o endereço da falha não vem dos nossos buffers.
  - **Disassembler:** com a permissão do usuário, o `envydis` foi compilado (`third_party/envytools`, `out/envytools`). O PS 23 em código de máquina tem os `texs` lendo os handles em c[0][0x690..0x6a8] e os `ldg` com endereço de 64 bits do descritor; o VS tem os `imnmx` dos limites. O código está correto.
  - **Hipótese:** coordenada NaN → LOD NaN, que escapa das comparações de limite e leva a busca para fora da imagem num endereço determinístico. Explica a dependência das instruções de textura (E falhou num programa com `textureLod`), o PS branco sem falha e o endereço fixo.
  - **`GuardTextureCoords`:** coordenadas, bias e LOD de `texture`/`textureLod` passam por `clamp(±1e6)`/`clamp(0,16)` (no Maxwell, o clamp de NaN dá um limite). No PC, 1212/1212 estágios compilam (2652 chamadas protegidas). Flag `dk_no_tex_guard` desliga.
- **Log 73 (`.logs/fiftyfirst`):** com o `GuardTextureCoords`, a falha continua no mesmo draw (programa 24, n1416), agora em `0x5c3955000`. Hipótese do NaN descartada.
  - **Padrão dos endereços (logs 64–73):** todos os endereços acima de 0x500000000 têm a palavra alta 0x5 (a mesma da nossa memória) e uma palavra baixa que é um float: `0xbf800xxx` = -1,0, `0x3f800xxx` = 1,0, `0x3f692xxx` ≈ 0,911, `0xc3955xxx` ≈ -298,6. A metade baixa de um endereço de 64 bits foi trocada por um valor de vértice ou de cálculo. Toda a memória do backend fica abaixo de 0x518000000, então não é bloco liberado.
  - **E/F revistos:** `dk_ps_notex` e `dk_ps_nossbo` falharam em *outros* programas (21 n2097 e 80 n1710, também modelos com skinning), não no 24.
  - **Verificador de hazards** (`scratchpad/hzcheck.py`, `dualcheck.py`, `latcheck.py`):
    - os 124 estágios do log 71 foram compilados com o `uam` do PC, desmontados com o `envydis` e simulados com as barreiras de escrita e leitura do Maxwell;
    - sem WAR ou RAW descobertos;
    - sem conflito nos pares de emissão dupla;
    - latências fixas iguais às do nouveau.
    - O escalonamento do UAM está correto.
  - **Perícia no `dk_debug`:**
    - o endereço da falha é extraído da mensagem do deko3d;
    - as tabelas de descritores têm cópia-sombra, conferida a cada frame e na falha, e as entradas alteradas são listadas;
    - na falha, procura-se o endereço como ponteiro de 64 bits e a palavra baixa de 32 bits no upload 0/1, no cache de vértices, nos descritores e nos UBOs;
    - o log de memória mostra também o endereço de CPU de cada bloco (o cache de vértices termina exatamente onde começam os descritores na GPU).
- **Log 74 (`.logs/fiftysecond`):**
  - **A (`dk_debug`):** falha no programa 31 (n2031), endereço `0x53e9e4000` (palavra baixa ≈ 0,309).
    - Descritores de imagem e de sampler intactos.
    - O endereço não aparece em nenhuma memória nossa, nem como ponteiro nem como palavra: o valor é calculado na GPU.
  - **B (`dk_ps_notex` + `dk_ps_nossbo`):** falha no programa 30 (n1866), `0x53f800000`, cliente 0x700. Compilando com essas transformações os PS da família do programa 23, eles ficam sem nenhuma instrução de memória (outros PS ainda têm um `tlds` de `texelFetch`).
  - **Verificações descartadas:**
    - laços (arestas de volta) e desvios no verificador de hazards: nada;
    - memória local: só o `p008` PS usa (144 B/thread, spills com offsets constantes); os shaders que falham, com e sem `GuardTextureCoords`, têm SPH com 0 de memória local e de CRS.
  - **Observação:** no work buffer da fila do deko3d, o constbuf do driver (endereços dos SSBOs e handles de textura de todos os estágios) fica logo depois da área de scratch.
  - **Hipótese atual:** os `ldg` têm limites corretos no código, então o endereço com float só pode vir do descritor de SSBO lido em c[0x0], corrompido na GPU.
  - **Nova instrumentação (`dk_debug`):**
    - o endereço do constbuf do driver é achado no objeto `DkQueue` pelos tamanhos das seções do work buffer;
    - antes e depois de cada draw, a GPU copia o constbuf para o anel de upload;
    - depois da espera, os descritores de SSBO do VS e do PS na cópia "antes" são comparados com os ligados, e as palavras que mudaram durante o draw são listadas.
- **Log 75 (`.logs/fiftythird`):** o constbuf do driver não foi encontrado no `DkQueue`, porque a busca exigia um endereço de GPU acima de 4 GB e a memória interna da fila pode ficar abaixo (já houve uma falha em `0x6ca0000`). A falha foi no programa 22 (n1416), em `0x5c3955000`, o mesmo endereço do log 73.
  - **Correção:** a busca aceita qualquer endereço de GPU não nulo; se ainda falhar, o log mostra as primeiras 1024 palavras do objeto. O layout de `QueueWorkBuf`/`MemBlock` foi conferido na tag v0.5.0 (a versão instalada).
- **Log 76 (`.logs/fiftyfourth`):** o constbuf do driver ainda não foi encontrado. O dump mostra os primeiros 4 KB do `DkQueue` quase todos zerados: o `NvGpuChannel` da libnx inclui 0x800 entradas de GPFIFO (16 KB), então o `QueueWorkBuf` fica depois de uns 18 KB. A busca agora vai até 32 KB e para no primeiro acerto; o dump de falha só mostra as linhas não zeradas. A falha foi de novo no programa 22 (n1416), em `0x5bf800000` (palavra baixa = -1,0).
- **Log 77 (`.logs/fiftyfifth`):** o constbuf do driver foi encontrado (work buffer em GPU `0x500020000`, scratch de 4 MB, constbuf em +0x400000).
  - Em todos os draws antes da falha, os descritores de SSBO do VS e do PS no constbuf eram os ligados e nada mudou durante os draws: **o constbuf do driver não é corrompido**.
  - No draw que falha (programa 21, n2613, `0x53dd27000`), a cópia "antes" veio zerada: a fila entrou em erro antes de a cópia chegar à memória, então essa medida não vale.
  - **Pergunta do usuário (cache):** o programa 21 carregou os dois estágios do cache do SD (`2 do SD`), como quase todos. Toda a verificação de hazards usou módulos compilados no PC; os módulos que o console usa (compilados no console, talvez por builds antigos, e guardados em `sdmc:/switch/gow3/dksh`) nunca foram comparados.
  - **Nova flag `dk_verify_uam`:** cada estágio é compilado mais duas vezes pelo UAM no console e comparado com o módulo usado (do SD ou da 1ª compilação). Diferenças vão para o log, e o GLSL e os dois módulos são salvos em `sdmc:/switch/gow3/uamcheck/`.
- **Log 78 (`.logs/fiftysixth`, `dk_verify_uam` + `dump_glsl`):**
  - No console, 50 estágios foram verificados e nenhum diferiu: o UAM é determinístico e os módulos do SD batem com uma compilação nova.
  - Os 100 módulos da pasta `dksh` do console são **idênticos byte a byte** aos compilados no PC a partir das mesmas fontes: o cache não é a causa, e a análise do código de máquina vale para o console.
  - Verificador de hazards nos shaders exatos desta rodada (barreiras, laços, emissão dupla) e novo verificador do cache de reuso de operandos (`reusecheck.py`, `reuse2.py`): nada.
  - **Causa encontrada:** nos 6 logs com o constbuf instrumentado (72 a 78), o programa que falha é sempre o **último que ficou pronto** antes da falha, e a falha vem no primeiro uso dele.
    - Os programas são copiados para a memória de código no meio do frame. O cache de shaders e o L2 só eram invalidados no início do frame. A GPU faz prefetch de instruções além do fim dos programas que executa, então pode guardar bytes velhos (zeros) onde o programa novo é escrito.
    - Com `dk_debug`, cada draw é enviado na hora, então o programa novo rodava com instruções velhas. Isso explica:
      - os endereços montados com registradores float;
      - a dependência do código (e não dos dados);
      - o determinismo;
      - os modelos com skinning: são os programas carregados naquele ponto da abertura.
    - **Correção:** `LoadShader` marca `g_code_dirty`, e o próximo draw faz `dkCmdBufBarrier(Full, Shader | L2Cache)` antes de ligar os shaders.
- **Log 79 (`.logs/fiftyseventh`):** com a invalidação dos caches de shader e de L2 depois de cada código novo, a falha continua (programa 21, n2613, `0x53f800000` = 1,0). Hipótese do cache de instruções descartada. A correlação "último programa carregado" vem de ser o primeiro modelo com skinning da cena. A invalidação fica, porque está correta.
  - **Verificador corrigido:** o `texs` em array 2D, com LOD ou com comparação de profundidade também lê `Ra+1`. Com isso e com a decodificação dos bits do `texs` conferida, continua sem hazards.
  - **Recuperação no `dk_debug`:** depois de uma falha, a fila é destruída e recriada, o programa culpado é bloqueado (`DkProgram::faulted`, os draws dele são pulados) e o jogo segue, até 24 vezes. Uma rodada lista todos os programas que falham, para comparar o que eles têm em comum com os que funcionam. A perícia de memória só roda nas 2 primeiras falhas, e o limite de mensagens do deko3d subiu para 400.
- **Log 80 (`.logs/fiftyeighth`, recuperação):**
  - A recriação da fila funciona no console: falharam e foram bloqueados os programas 22 (n1416, `0x53ea1a000`), 31 (n1926, `0x5bf477000`) e 21 (n2613, `0x53f800000`), nos frames 792–793, e o jogo seguiu.
  - Por volta do frame 906 o processo morreu no meio de um draw, sem mensagem do deko3d (o log é gravado com flush a cada linha) e sem `[CRASH]`. O usuário viu um erro logo depois da primeira música (cutscene inicial). Memória do processo em 3185/3189 MB.
  - **Comparação:** os programas 22, 26, 27 e 28 têm o **mesmo VS** (texto idêntico) e PS diferentes. Se 26–28 desenharem sem falha, a causa está no PS. Contagem de recursos dos PS (texturas, `texelFetch`, leituras de SSBO, arrays): nada separa os três culpados dos outros.
  - **Novo:**
    - a cada 300 frames, `[deko3d] draws por programa: N:draws ...; bloqueados: ...`;
    - o `status.txt` mostra a etapa do `dk_debug` (`esperando a GPU`, `recriando a fila`), para saber onde o processo morre.
- **Log 81 (`.logs/fiftyninth`):**
  - Até o frame 960, os programas com skinning desenharam centenas de vezes (20:235, 21:175, 24:105, 27:30, 22:15...). Só dois falharam: o 25 (n2613, depois de 4 draws bons) e o 35 (n1923, depois de 1).
  - **Conclusão:** a falha não é do código de um programa, e sim dos dados de certos draws (animação/skinning do quadro). Os números dos programas mudam entre as rodadas, mas os draws que falham se repetem (n2613, n1416, n1923/n1926).
  - O processo morreu de novo na mesma parte (frame ~964, `status.txt`: "draw: depois da espera"), sem mensagem.
  - Samplers revistos (`SamplerFor`): sem anisotropia, sem bias de LOD e com modos de wrap normais.
  - **Flags de bisseção novas:**
    - `dk_ps_const_inputs`: as entradas do PS viram constantes;
    - `dk_vs_finite`: `gl_Position` e as saídas `vec4` do VS limitadas a ±1e5 (NaN vira limite).
    - As duas transformações foram validadas com o UAM do PC.
- **Log 82 (`.logs/sixtieth`):**
  - **C (`dk_ps_const_inputs`):** nenhuma falha na abertura; chegou ao **menu inicial** (frame 3695, 127 s), sem o erro de execução. Só no menu houve uma falha diferente (programa 21, n2604, endereço `0xa00000`).
  - **D (`dk_vs_finite`):** falhas iguais (n1923 `0x5bf597000`, n1416 `0x53ea1a000`); morreu no frame ~870.
  - **Leitura:** a causa está no PS. Limitar os valores das saídas do VS não muda nada; trocar as entradas do PS por constantes muda todo o código gerado e resolve.
    - Junto com as falhas esporádicas (o mesmo programa desenha várias vezes e falha numa), isso aponta para temporização do hardware na agenda de instruções.
    - Os endereços são registradores float.
  - **PS pequeno da malha n1923** (programa 35 do log 81), desmontado: 2 `texs` com coordenadas de `fs_in_attr0` e 3 `ldg` com índice constante, tudo com barreiras corretas. Há pares em emissão dupla: um `fadd32i` (ALU) junto com o 2º `texs` e um `mov32i` junto com um `ipa`.
  - O Mesa atual desliga a emissão dupla no GM107 (`canDualIssue` devolve `false`); o UAM (Mesa 19 + deko) permite ALU + não-ALU.
  - **Mudança no UAM** (`nv50_ir_target_gm107.cpp`): `canDualIssue` e `isReuseSupported` devolvem `false`. Os módulos deixam de ser byte a byte iguais aos do `uam` original. `UamVersion` = 2 entra no hash do cache DKSH, então os módulos antigos do SD não são reaproveitados.
- **Log 83 (`.logs/sixtyfirst`, UAM sem emissão dupla e sem reuso):** as falhas continuam: programa 21 (n2097, `0x53dd6c000`), 22 (n1416, `0xbf008000`, agora com a palavra alta 0) e 31 (n1923), todos no frame 877.
  - Hipótese do agendamento descartada. A mudança no UAM foi revertida e `UamVersion` voltou a 0, então os módulos antigos do SD voltam a valer.
  - **Flags de bisseção novas:**
    - `dk_ps_nomem`: o PS sem nenhuma leitura de memória (`texture`, `textureLod`, `texelFetch`, `textureSize` e SSBO), mas ainda interpolando as entradas. No PC, 72/73 PS compilam; a falha é uma amostragem de sombra.
    - `dk_tex_const_coords`: as funções `gow3_fin` da proteção de coordenadas devolvem constante, ou seja, só as coordenadas e o bias de textura do PS ficam fixos.
- **Log 84 (`.logs/sixtysecond`):**
  - **E (`dk_ps_nomem`):** sem falhas na abertura; chegou ao menu (frame 3611). Uma falha no menu (programa 30, n1710, `0x5be6eb000`), como no C.
  - **F (`dk_tex_const_coords`):** 4 falhas nos frames 795–797, como sempre.
  - **Leitura:** a falha exige o PS ler memória **e** receber entradas interpoladas; o valor das coordenadas não importa. Com coordenadas fixas, sobram como suspeitos as leituras de SSBO e os `texelFetch`.
  - **Comparação com o Mesa 26.2** (`~/Projetos/IA_NSP/nxvk`, codegen nouveau): `insertBarriers` igual; `setDelay` com diferenças pequenas; `canDualIssue` desligado lá (já testado); e a "fincs-edit" do UAM emite as leituras globais como **`LDG`** (`ldg e ... ncg[]`, pela unidade de textura T1), enquanto o upstream, e portanto o GL do console que nunca falhou nesses draws, emite **`LD`** genérico (pelo L1).
  - **Mudança:** o UAM emite `LD`/`ST` (`emitLD`/`emitST` idênticos aos do upstream). No PC, os 142 estágios do log 81 compilam. `UamVersion` = 3, então o cache é recompilado.
- **Log 85 (`.logs/sixtythird`, UAM com `LD`/`ST`):** não deu para testar a correção.
  - Com `UamVersion` = 3, o console recompilou tudo; no frame ~950 só 16 programas estavam prontos (fila de 57), e os programas com skinning ainda não tinham desenhado.
  - Houve um `GPU rejected command list` (info32 = 32, erro de pushbuffer, não de página) no draw 1 do frame 916, o mesmo erro antigo dos logs longos. A recuperação bloqueou o programa 1 (3115 draws bons), e o processo morreu ~40 frames depois, como em todas as rodadas com recuperação.
  - **Mudanças:**
    - a recuperação só bloqueia o programa quando a falha é de página;
    - o cache DKSH é gerado no PC com o UAM novo (108 módulos das fontes dos logs 78/80/81, mesmo hash do console com `UamVersion` = 3) em `out/switch_release/switch/gow3/dksh`, para copiar para o SD.
- **Log 86 (`.logs/sixtyfourth`, cache DKSH gerado no PC, `LD`/`ST`):** os módulos vieram do SD (67 programas com `2 do SD`), mas as falhas continuam: programas 21 (n2097, `0x53f800000`), 22 (n1416, `0x5c392c000`) e 31 (n1923), no frame 885. **`LDG` → `LD` não resolveu.** A mudança fica (é o que o upstream faz).
  - O processo morreu de novo depois das recuperações, com o `status.txt` em "esperando a GPU (dk_debug)": a fila recriada trava, provavelmente esperando a swapchain ou fences da fila antiga. É um efeito da ferramenta de depuração.
  - **Leitura:** o PS que falha (n1923) só lê constantes em `c0` (descritores de SSBO e handles de textura); os UBOs ficam em `c2`/`c3` (deko3d: UBO N → slot 2+N).
    - Qualquer operação da unidade T1 (textura ou SSBO) falha quando o PS também interpola atributos, com endereços de valores típicos de atributos (normais, posições).
    - Isso sugere mistura entre o armazenamento de atributos e o cache da T1, cuja divisão é configurada pelo driver.
  - **Flags novas** (desvios nossos dos padrões do deko3d na criação da fila):
    - `dk_default_scratch`: scratch por warp padrão (2 KB, contra 16 KB);
    - `dk_graphics_only`: fila só de gráficos (sem Compute; nada usa compute).
- **Log 87 (`.logs/sixtyfifth`):**
  - **G (`dk_default_scratch`, scratch de 512 KB):** falhas nos programas 21 (n2613, `0x53f800000`) e 31 (n1926).
  - **H (`dk_graphics_only`):** falhas nos programas 22 (n1416, `0x53f62a000`), 31 (n1923) e 21 (n2613).
  - A configuração da fila não é a causa.
  - **Nova hipótese:** o endereço mais comum tem a palavra baixa `0x3f800000` = 1,0, exatamente o que um placeholder branco devolve. Se o resultado de uma textura cair, de forma assíncrona, num registrador diferente do previsto, ele vira o endereço de um SSBO ou textura depois. O `texs` (emissor e restrições de RA) é idêntico ao do Mesa 26.2, mas o teste é barato.
  - **Flag `dk_placeholder_gray`:** placeholders com 64/255. Se o endereço mais comum passar a `0x53e808000` (≈0,251), os valores vêm de resultados de textura.
- **Log 88 (`.logs/sixtysixth`, `dk_placeholder_gray`):** com os placeholders cinza (0,251), o draw n2613, que sempre falhava em `0x53f800000` (1,0), falhou em **`0x53e027000`** (≈0,127). O n1416 falhou em `0x5bf800000` e o n1923 em `0x5bf597000`.
  - **O valor que vira endereço acompanha os resultados de textura.**
  - O tratamento do `texs` (escolha, restrições de RA e emissor) é idêntico no UAM e no Mesa 26.2, mas a forma escalar (`TEXS`/`TLDS`, dois destinos `Rd0`/`Rd1`) é a candidata: se o hardware gravar um componente fora dos registradores previstos (por exemplo, o 4º com máscara `rgb`), um registrador "livre" é sobrescrito de forma assíncrona.
  - **Mudança no UAM:** `isScalarTexGM107` devolve `false`, então só `TEX`/`TLD` normais, com componentes contíguos. No PC, os 142 estágios dos logs 80/81 compilam.
  - `UamVersion` = 4, e o cache DKSH foi regenerado no PC (108 módulos, `out/switch_release/switch/gow3/dksh`).
- **Log 89 (`.logs/sixtyseventh`, UAM sem `TEXS`):**
  - Todos os programas vieram do cache gerado no PC. **Nenhuma falha de GPU até o frame ~1035**, enquanto todas as rodadas anteriores falhavam entre os frames 766 e 890.
  - O jogo fechou no frame ~1035 (início da cutscene, 22 s) sem nada no log.
  - **Cartão SD lido pelo MTP do KDE:** `kioclient ls/cat "mtp:/DBI MTP Responder/1: Cartão SD/..."`. A pasta `switch/gow3` só tem as flags `deko3d` e `dk_debug`, o `dksh` e arquivos antigos do GL; nada interfere.
  - **`atmosphere/erpt_reports`** (relatório de erro em msgpack, decodificado aqui), de 2026-10-28 15:22:42:
    - código **`2520-0000`**;
    - `GpuErrorFaultAddress` = `0x53f800000`, `GpuErrorFaultInfo` = `0xa00`, leitura, canal 2;
    - aplicação = a takeover sobre o título do Zelda TotK.
    - O sistema fechou o processo por falha de página da GPU. As mortes "sem log" das rodadas com recuperação devem ter a mesma causa.
  - O `status.txt` mostra a thread de GPU ociosa: a falha veio do envio do fim do frame, que no `dk_debug` só tem o blit de apresentação. No Maxwell o blit passa pelo pipeline 3D e lê pela T1.
  - **Mudanças no `dk_debug`:**
    - o blit de apresentação é enviado e esperado separadamente (`Checkpoint`);
    - o `status.txt` mostra a descrição da operação que a GPU está executando (o processo pode ser fechado antes de o log ser gravado).
- **Log 90 (`.logs/sixtyeighth`) + relatórios de erro do SD** (`atmosphere/erpt_reports`, lidos por MTP):
  - Cada falha de página gera um relatório `2520-0000` com endereço e info. Os relatórios das rodadas 67 (15:22:39–42) e 68 (15:31:12–15) mostram 3 falhas cada, então **sem `TEXS` as falhas continuam**. Na rodada 67 o log não as registrou porque o processo morreu antes.
  - O fechamento no frame ~1036 **não é falha de GPU** (nenhum relatório depois das 3 falhas): o `status.txt` mostra a fila recriada parada num draw simples (programa 5, triângulo de tela cheia). É a recuperação do `dk_debug` que trava a fila nova; a recuperação serve só para listar programas.
  - **Valores das falhas:** n2613 acompanha a cor das texturas (1,0 → 0,127 com cinza); n1923 dá sempre `0x5bf597000` (−0,849), mesmo com cinza; n1416 varia (0,316 / 0,911 / 0,885 / −292 / −1,0). Um valor float "vivo" de outro registrador aparece no registrador de endereço.
  - **Verificado:** nenhum estágio usa registrador além do `num_gprs` do DKSH (148 estágios, contando pares, `b64`/`b128` e destinos de `tex`/`texs`).
  - **Descartados até aqui:**
    - escalonamento (barreiras, latências, laços, emissão dupla, reuso);
    - `LDG` → `LD`;
    - `TEXS`;
    - configuração da fila (scratch, compute, zcull);
    - constbuf do driver, descritores e cache DKSH;
    - push constants;
    - NaN nas coordenadas e nas saídas do VS.
- **Agendamento "seguro" no UAM (flag `dk_safe_sched`; `GOW3_UAM_SAFE=1` no `uam` do PC):**
  - toda instrução espera as 6 barreiras (`wt 0x3f`) e usa a pausa máxima (`st 0xf`), sem emissão dupla e sem reuso;
  - nenhuma instrução se sobrepõe a outra dentro do shader; é lento, só para teste.
  - Se as falhas sumirem, são uma corrida dentro do shader, e o próximo passo é achar quais esperas bastam.
  - Na interface: `gow3_uam_set_safe_sched()` (exportada pelo `build_switch.py`). O modo entra no hash do cache DKSH (bit 16).
  - O cache gerado no PC tem os dois modos (216 módulos).
  - Ideia do usuário: "micro pausas". As pausas entre draws (`dk_debug`) não resolvem; esta é a versão dentro do shader.
- **Log 91 (`.logs/sixtyninth`, `dk_safe_sched` + `dk_debug`):** **nenhuma falha de GPU em 29470 frames (990 s)**; passou pela abertura, pelo menu e pela gameplay. 245 programas, 0 falhas.
  - **A causa das falhas de página é uma corrida dentro do shader**, que o agendamento do UAM (Mesa 19 + deko) não evita no hardware do Switch.
  - Custo com `dk_debug`: envio de 212–443 ms por frame.
  - **Níveis parciais para afinar:**
    - 2 = `dk_safe_mem`: espera total antes de cada instrução de memória/textura e na instrução seguinte;
    - 3 = `dk_safe_ipa`: o mesmo em volta das interpolações.
    - No PS do n1923 isso dá 41 e 85 esperas totais, contra uma por instrução no nível 1.
  - O cache DKSH gerado no PC cobre os níveis 0–3 de todas as fontes recebidas até aqui (155 fontes, 620 módulos).
- **Log 92 (`.logs/seventieth`):**
  - **J (`dk_safe_mem` + `dk_debug`):** **nenhuma falha em 18600 frames (749 s)**.
  - **K (`dk_safe_ipa`):** as falhas de sempre (programas 21, 22, 31).
  - **Conclusão:** basta cercar as instruções de memória/textura. A instrução espera tudo o que veio antes, e a seguinte espera por ela. **O nível 2 é o padrão**; `dk_safe_sched` = 1, `dk_safe_ipa` = 3, `dk_unsafe_sched` = 0 (o agendamento do UAM).
  - **L (`dk_safe_sched` sem `dk_debug`):** parou no frame 8 com `GPU rejected command list`.
    - **Causa:** o `dkCmdBufClear` do `BeginFrame` volta a escrita para o começo do último pedaço de memória de comandos, que contém o frame anterior ainda em execução na GPU. O frame novo sobrescrevia comandos em uso.
    - Com `dk_debug` não aparecia, porque tudo já tinha terminado; é o mesmo erro dos logs longos antigos.
    - **Correção:** o `BeginFrame` pega um pedaço novo do slot do frame (`AddCmdMemory`) logo depois do `dkCmdBufClear`.
- **Log 93 (`.logs/seventyfirst`, deko3d sem `dk_debug`, nível 2 padrão):** **estável**: 15600 frames (588 s), sem falha de GPU nem comando recusado.
  - Na gameplay, por frame: envio (gravação na CPU) ~70 ms, present (esperando a GPU terminar o frame anterior) ~50 ms, esperando o jogo ~80 ms.
  - Draws por fase: vértices 12,6 ms, buffers 8,9, programa 5,8 e **chamada 0,2 ms** (no GL eram 50–95 ms).
  - O usuário relata travamentos e áudio engasgando nos dois renderers. Na tela só se veem silhuetas (barra de vida): **o deko3d ainda usava placeholders brancos no lugar das texturas do jogo**.
  - **Texturas do jogo no deko3d:**
    - **Decodificação compartilhada:** `Gow3::DecodeGuestImage` (`gow3_texture_decode.h`) é o layout e o destiling do loader do GL, sem GL; o GL passou a usá-la (validado no Eden: 3045 texturas carregadas).
    - **No deko3d:** cada T# vira uma `DkImage` (2D, 2D array ou 3D) com os níveis copiados pelo anel de upload (`dkCmdBufCopyBufferToImage`), formatos incluindo BC1–BC7 e swizzle do T# na view.
    - **Cache:** LRU com orçamento (`tex_budget_mb`, 48 MB) e lado máximo (`tex_max_dim`, 256); até 32 carregamentos por frame; recarga quando o hash amostrado muda.
    - **Memória:** blocos de 4 KB para texturas, em vez de 128 KB.
    - **Descritores reciclados** dois frames depois de liberados.
    - Cubos, 1D, MSAA e sombra continuam como placeholder.
- **Log 94 (`.logs/seventysecond`, texturas do jogo no deko3d):** primeira vez com imagem de verdade. A cutscene aparece; no menu, Kratos e o cenário estão texturizados (foto). 15561 texturas carregadas, 0 não suportadas; 23700 frames.
  - **Problemas relatados:** tudo que é vermelho fica azul; no menu, uma "tela menor por cima"; na gameplay, faixas vermelhas, azuis e pretas, e personagens como sombra; lentidão com a CPU folgada. O jogo fechou depois da 3ª cutscene.
  - **Fechamento:** "anel de upload do frame cheio" (as texturas agora também passam por ele), um SSBO ficou com endereço 0, falha de página em `0x0`, e o deko3d abortou no `dkQueuePresentImage` com a fila em erro (`stderr.log`).
    - **Correções:**
      - as texturas usam no máximo 1/4 do anel por frame e nenhuma quando ele passa da metade;
      - o draw com upload que não coube é descartado (`g_upload_failed`), em vez de ler o endereço 0;
      - o present verifica a fila antes de apresentar.
  - **Vermelho ↔ azul:** o tradutor do shadPS4 reordena as saídas do PS conforme o `COMP_SWAP` do color buffer (`ColorBuffer::Swizzle`), então um alvo com a ordem alternativa (BGRA, a da tela do PS4) guarda os canais em BGRA. O renderer ignorava isso.
    - **Correções:**
      - `Target::swapped`;
      - o present lê esses alvos com uma view BGRA8;
      - alvos amostrados como textura usam o swizzle do T# (`DstSelect`), como as texturas do jogo.
    - O GL tem o mesmo defeito (o "tom azul" de rodadas antigas).
- **Log 95 (`.logs/seventythird`):** as cores da cutscene ficaram certas. No menu, tudo some, ficando um ponto (foto); na gameplay, tudo branco/cinza.
  - **Causa:** o cache de texturas estava cheio (47 de 48 MB) com só 29 texturas, e com ~220 recargas a cada 300 frames: os vídeos (cutscene e o fundo animado do menu) criavam uma textura nova a cada quadro. Sem espaço, o resto ficava no placeholder branco.
  - **Correções:**
    - textura reescrita pelo jogo é atualizada **no lugar** (mesma `DkImage`; a cópia roda depois dos draws dos frames anteriores);
    - o descarte aceita texturas não usadas neste frame (os blocos esperam dois frames);
    - orçamento padrão de 96 MB;
    - o log mostra as texturas de 1 MB ou mais.
  - **Flag `dk_no_target_swizzle`:** alvos amostrados sem o swizzle do T#, para separar essa mudança do log 94, caso o cinza persista.
- **Log 96 (`.logs/seventyfourth`, com e sem `dk_no_target_swizzle`):** igual nas duas rodadas, então o swizzle não é a causa (sem ele ficou mais lento). O cache tem 58 texturas em 79 MB.
  - As texturas grandes são os planos do vídeo (Y 1920x1080 R8, UV 960x540 RG8, em endereços que giram) e uma **R32F 1920x1080 (8,6 MB) em `0x3643b30000`, que é o buffer de profundidade** (alvo 6, ZF32, 1024x576).
  - **Causa do branco na gameplay:** `BindTextures` só reaproveitava alvos de cor. A profundidade amostrada como textura vinha da memória do jogo, onde a GPU nunca escreve (lixo ou zeros), daí neblina e iluminação erradas.
  - **Correção:** alvos de profundidade são amostrados direto (`sampler2D`, ou sombra com comparação).
  - **"Tela menor por cima"** (foto `linha.jpg`): os alvos eram criados com o pitch como largura (2048x1152 para uma imagem de 1920x1080), e um alvo amostrado com coordenadas normalizadas mostrava o quadro encolhido (×0,94).
  - **Correção:** `TargetSize` usa as tesouras de tela e genérica, quando cabem no pitch, como tamanho (como as dicas de tamanho do shadPS4). O alvo só é recriado para crescer ou mudar de formato.
- **Log 97 (`.logs/seventyfifth`):** a aplicação fechou no frame ~743 com falha de página em `0x515fa0000`, dentro do bloco do alvo 30.
  - O mapa de sombras (`0x7402490000`, ZF32) foi recriado várias vezes, porque as tesouras de cada passada davam tamanhos que cresciam numa dimensão e encolhiam na outra (382x414 → 406x412 → 333x610).
  - **Erro antigo exposto:** ao recriar um alvo, o `Target` fica no mesmo lugar do `g_targets`, então `BindTargets` via o mesmo `DkImage*` e não religava; a GPU seguia desenhando no bloco liberado.
  - **Correções:**
    - `g_rebind_targets` força o novo bind depois de uma recriação;
    - o tamanho novo é a união com o anterior (máximo por dimensão).
- **Log 98 (`.logs/seventysixth`):** depois de pular a cutscene, falha de página de **escrita** (info `0xf82`) no início do bloco do alvo 36. O mapa de sombras (`0x1ef6090000`) foi recriado três vezes no mesmo frame (560x616 → 560x620 → 560x646): com o tamanho pelas tesouras, cada passada revela um pouco mais, e cada recriação perde o conteúdo e deixa escritas pendentes no bloco liberado (provavelmente o Zcull).
  - **Nova estratégia para a "tela menor":**
    - os alvos voltam ao tamanho da superfície (pitch), que é estável;
    - `ScaleTargetCoords` multiplica, no PS, as coordenadas normalizadas de `texture`/`textureLod`/`textureGrad` dos samplers 2D por `gow3_tex_scale4[unit].zw` (helpers `gow3_uv`), acrescentando o bloco `Gow3Draw` se faltar;
    - em `BindTextures`, para um alvo, zw = (largura/altura do T#) / (superfície), limitado a 1; para texturas, 1.
  - No PC, os 73 PS do log 81 compilam com a transformação. Só os PS mudam de hash (os VS seguem no cache).
  - Ficam: a união de tamanhos e o novo bind após recriação.
- **Log 99 (`.logs/seventyseventh`):**
  - **Menu correto** (foto): cores, Kratos, lâminas, sem a "tela menor".
  - **Gameplay em blocos e faixas coloridas** (foto), como as "faixas vermelhas e azuis" do GL; os dois usam o mesmo decodificador. 12937 texturas carregadas, 375 residentes (95 MB).
  - **Desempenho:** overlay com CPU a 100% na gameplay e GPU a ~84% no menu; ~70 ms de gravação, 20 ms de espera da GPU e 36 ms de espera do jogo por frame; o anel de upload encheu de novo (7135 envios de vértices pelo anel).
  - O destiling (`MicroTiledAddr`/`MacroTiledAddr`) foi comparado com o `tiling.comp` do shadPS4: confere.
  - A captura de quadros do GL no Eden (`dump_frames`) sai toda preta e não serve para isso.
  - **Flag `dump_textures`:** até 200 texturas decodificadas (nível 0, 1ª camada, ≥ 64 px) em `sdmc:/switch/gow3/texdump/<endereço>_<w>x<h>_<data>_<number>_t<tiling>.bin`, para converter e conferir no PC.
- **Log 100 (`.logs/seventyeighth`, `dump_textures`):** 281 texturas (BC1/BC3 com tiling 13, vídeo R8/RG8 linear) decodificadas no PC com um decodificador BC próprio. A folha de contato mostra as texturas **corretas**: rosto e pele do Kratos, ícones ○/✕, armadura, rochas, céu (as laranja são mapas de normais BC3). **O destiling não é a causa das faixas.**
  - **Relato do usuário:** no menu faltam ícones e textos (NEW GAME...), e os olhos e dentes do Kratos aparecem por cima da pele; a gameplay segue com texturas quebradas.
  - **Olhos e dentes por cima da pele** é o sintoma de culling invertido (o interior da cabeça aparece). Em `ApplyViewport`, com `yscale` negativo (estilo D3D) o giro não é invertido, mas a orientação vertical do nosso viewport é a oposta. Para testar sem compilar: as flags `flip_winding` e `dk_no_cull`, agora registradas no log.
  - Nesta rodada não houve anel cheio nem draw descartado. **Flag `dk_no_uv_scale`:** alvos amostrados sem a escala zw (`ScaleTargetCoords`), para saber se os ícones sumiram por ela.
  - **`skip_cutscenes` (pedido do usuário):** em `hle_file.c`/`translate`, os vídeos `.BSF` e os áudios `.XVAG` sob `/CINEMATICS/` respondem "não encontrado". No Eden, as cinemáticas da abertura foram puladas e a gameplay começou antes de 300 s (frame 9000, sem crash), contra ~560 s antes.
- **Log 101 (`.logs/seventyninth`, A/B/C com e sem `skip_cutscenes`):**
  - **Culling:**
    - A (`flip_winding`): tudo vira "chuva" e clareia; não aparecem o Kratos nem o menu.
    - B (`dk_no_cull`): o rosto do Kratos fica certo (olhos para frente), mas o menu continua vazio.
    - C (`dk_no_uv_scale`): olhos para fora e a "tela menor" de volta, então a escala zw está certa e fica.
    - Conclusão: a orientação geral está certa; só alguns draws (a pele do rosto) têm as faces da frente descartadas.
    - **Novas flags de bisseção:** sem culling só para os draws que descartam a frente (`dk_nocull_front`), com frente horária (`dk_nocull_cw`), espelhados (`dk_nocull_flip`) ou não espelhados (`dk_nocull_noflip`).
    - O relatório "draws por programa" agora traz `/c<máscara>`, com os estados de culling de cada programa (bit `cull_front | cull_back<<1 | cw<<2 | flipped<<3`).
  - **Menu vazio em todas as variantes:** no menu, ~4 draws por frame caem em "sem alvo" (nem cor nem profundidade). O log agora detalha os 24 primeiros após o frame 600 (`draw sem alvo`: cb0, formato, máscara, profundidade e stencil).
  - **`skip_cutscenes` travava:** depois de pular a OPENINGINT, o nível (R_POSHORSE00) nunca começava, com 0 draws. Isso também acontecia no Eden; a validação do log 100 estava errada.
    - O player de vídeo (`FUN_001f1d20`; início em `FUN_001f2fa0`) trata um `.BSF` que não abre como fim do vídeo, mas o nível não continua.
    - **Nova forma:** o vídeo abre normalmente e, a cada flip (`runtime_file_skip_video_tick`), quando o primeiro quadro já apareceu (byte `0x1a7913c`) e o vídeo está tocando (`0x1a7913d`), grava `0x1a79258 = 1`. É o que o botão de pular faz (`FUN_001f1b50(0)`).
    - No Eden:
      - OPENINGCREDITS e OPENINGINT foram puladas;
      - o nível carregou (POSSKYBOX_050, R_SOULCERBERUS00) e a gameplay começou (vozes, música, ~1200 draws);
      - a PSDNINT não foi pulada (toca junto com a gameplay).
- **Log 102 (`.logs/eightieth`, D–G com uma flag `dk_nocull_*` cada):**
  - Nenhuma flag sozinha conserta o rosto. A gameplay segue com listras e arrasto.
  - **Máscaras `/c` por programa:**
    - `c40` (descarta trás, frente horária, sem espelho): quase todos os programas;
    - `c4` (descarta trás, frente anti-horária): programas 17 e 60, os mais desenhados;
    - `c4000` (descarta trás, frente horária, espelhado): programas 1 e 3.
  - E (sem `c4`) e G (sem `c4000`) falham; só o B (nenhum culling) conserta. Os grupos `c4` e `c4000` são os draws cuja frente sai **anti-horária** (`DkFrontFace_CCW`) no deko3d. O A (`flip_winding`) os torna horários e estraga os `c40`.
  - **Correção (padrão):** os draws com frente anti-horária ficam sem culling.
    - `dk_cull_all` volta ao modo antigo;
    - `dk_cull_swap` testa se o problema é o `DkFrontFace_CCW`: usa frente horária com a face oposta (mesmas faces, mantendo o culling).
  - **Menu vazio:** os "draws sem alvo" são RectList com PS 0, máscara de cor 0, z e stencil desligados, sobre os dois buffers de profundidade (descompressão/resumo de HTILE). Não são os itens do menu.
  - **`dk_dump_targets` (debug):** nos frames listados no arquivo (padrão 1200 e 2400), cada alvo de cor vai para `sdmc:/switch/gow3/rtdump/` em texels lineares. `tools/rtdump_to_png.py` converte para PNG, para ver em qual passada o menu se perde.
  - O usuário lembra que o menu estava correto no renderizador GL.
- **Log 103 (`.logs/eightyfirst`, H: padrão, I: `dk_cull_swap`, J: `dk_dump_targets`):** o rosto segue errado em todas.
  - **O dump dos 27 alvos (frames 1200 e 2400)** mostra o globo ocular inteiro e os dentes por cima das pálpebras e lábios já na cena iluminada.
  - O alvo R32F `0x2b66a0000` (profundidade copiada pelo jogo) vale **~0,5000–0,5002 na cabeça inteira**.
  - **Causa:** o device estava em profundidade 0..1, e os draws -w..w (`ClipSpace::MinusWToW`, os do menu) usavam viewport `zoffset..zoffset+zscale` com *depth clamp*. Todo z/w < 0 virava `zoffset` (0,5), então pele, olhos e dentes empatavam, e o último desenhado vencia (LEQUAL). O "sem culling" do teste B só mascarava isso: as faces de trás da pele, desenhadas depois, cobriam os olhos.
  - **Correção:**
    - device com `DkDeviceFlags_DepthMinusOneToOne`;
    - viewport `near = zoffset - zscale`, `far = zoffset + zscale`, que dá `zoffset + zscale*z/w` nos dois espaços de clip, como o `glDepthRange` do GL;
    - *depth clamp* só quando o jogo desliga o z clip;
    - o caminho sem clip usa `-1..1`.
    - `dk_depth_01` volta ao modo antigo.
  - Limitação: draws `ZeroToW` deixam de recortar `z/w` em `[-1, 0)` (ficam abaixo de `zoffset`).
  - O culling volta ao normal. `dk_nocull_ccw` e `dk_cull_swap` ficam como flags de debug.
  - `tools/rtdump_to_png.py` converte os dumps (precisa do numpy, instalado em `.venv-nx`).
- **Log 104 (`.logs/eightysecond`, K: padrão, L: `dk_dump_targets`):**
  - **Rosto do Kratos correto** (foto), e o logo GOD OF WAR III voltou ao menu: a correção da profundidade do log 103 confirmada.
  - **Ainda faltam os itens/ícones do menu.** No menu, nenhum draw é pulado por falta de programa ou de textura. Os itens são desenhados, mas não aparecem nos alvos (dump L).
  - **Gameplay:** o contador "sem programa" vai de 23 mil (frame 2100) a 740 mil (frame 4200). Os shaders da fase esperam até 2 minutos na fila de compilação (tradução de 100–250 ms cada, em uma thread), e os draws deles são pulados até lá. Isso explica boa parte da imagem quebrada.
  - **Flag `dk_trace_frame` (debug):** nos frames listados no arquivo (padrão 1200), cada draw vai ao log com:
    - programa, primitiva, alvo, máscara, blend, profundidade, culling e viewport;
    - texturas (endereço, tamanho, formato, seleção de canais, placeholder).
    - Os draws pulados por falta de programa também entram.
- **Log 105 (`.logs/eightythird`, `dk_trace_frame` vazio e com `1500 2000`):** nenhuma linha de trace, embora o arquivo tenha sido lido ("dk_trace_frame: 1 frames") e o jogo tenha passado desses frames (o código está no binário). A causa não foi achada.
  - **Mudança:** o trace começa no primeiro frame igual ou posterior ao pedido e registra `trace: inicio/fim no frame N`. Com isso, o próximo log mostra se o disparo acontece.
  - **Compilação de shaders (gameplay):** a tradução GCN→GLSL leva em média 169 ms por programa (400 programas: ~68 s de CPU), numa thread de prioridade baixa no núcleo 2, dividido com o jogo (o processo só tem os núcleos 0–2). O cache DKSH só pula o UAM.
    - **Próximo passo proposto:** guardar no SD a tradução (GLSL + metadados de binding), para a fila sumir a partir da segunda execução.
- **Log 106 (`.logs/eightyfourth`, `dk_trace_frame`):** o trace funcionou (763 draws do frame 1200).
  - **Os textos e ícones do menu** são os programas 77, 92 e 79 (quads `n6` no alvo final), com blend SrcAlpha/InvSrcAlpha e LEQUAL sem escrita.
    - Cada um amostra a fonte (Format8, seleção `0004`: alpha = R) e um **alvo de máscara `0x1a0dc90000`** (960x540, BGRA, seleção `6547`).
    - Essa máscara é escrita pelo draw #217 (programa 73) **só no canal azul** (`CB_TARGET_MASK 0x44`).
  - **Causa:** o PS traduzido grava os componentes na ordem da memória (`export.cpp`: canal c = componente `Map(c)`), mas a máscara de escrita seguia nos componentes lógicos. No alvo BGRA, o azul lógico era gravado no vermelho da memória, o texto lia azul = 0 e ficava com alpha 0. O GL não mostrava o defeito porque ainda não aplicava a troca de canais (o bug vermelho/azul).
  - **Correção:** em `ApplyState`, a máscara de cada alvo é reordenada com `ColorBuffer::Swizzle()` (bit c da memória = bit `Map(c)` lógico). As cores de limpeza já vêm em ordem de memória.
- **Log 107 (`.logs/eightyfifth`):** **menu 100% correto** (foto: NEW GAME/LOAD/OPTIONS/TREASURES, "Select", logo), confirmando a correção do log 106.
  - **Troca de idioma "bugou tudo":** o jogo recarrega `R_LANG_<xx>.WAD` (FR, BR, LA, EN) no mesmo bloco de 1 MB. As texturas passam de 122 para 212 (muitas em endereços já usados).
  - O cache verificava as texturas com `SampleSum` (256 bytes iniciais + 64 amostras). Num atlas de fonte, quase todo em branco, a troca não é percebida e a textura antiga continua em uso.
  - **Correção:** as texturas do jogo usam `DenseSum` (8 bytes a cada 64, no máximo 16K amostras), uma vez por frame em cada textura usada. O cache de vértices continua com `SampleSum`.
  - A gameplay segue igual (fila de tradução de shaders, log 104).
- **Log 108 (`.logs/eightysixth`): tela preta e sem som.** Não tem relação com o `DenseSum`.
  - O loader pôs a pilha principal em +1055 MB da região de stack (2 GB), partindo-a em faixas de 1022 e 958 MB. Nas execuções normais ela fica no fim (+1982 MB, uma faixa de 1950 MB).
  - Nenhuma faixa comporta o pool de GPU do jogo (1426 MB). O pool veio do heap, que ficou com 12 MB livres; o motor do jogo não terminou de iniciar ("Memoria do motor pronta" ausente). A imagem também foi para outro lugar (`0x3fe40000`).
  - **Correção:** `lazy_mem_pool_fits()`. Quando o pool não cabe, `main` usa `envSetNextLoad(argv[0], "... --relaunch N")` e encerra, e o homebrew loader recarrega o NRO com outro layout aleatório (até 3 vezes). A execução recarregada registra "NRO recarregado N vez(es)". No Eden (layout normal) a inicialização não mudou.
- **Log 109 (`.logs/eightyseventh`):** pilha principal em +1080 MB de novo (faixas de 1048 e 934 MB). A recarga pelo `envSetNextLoad` foi pedida, mas a execução recarregada caiu em `memset` dentro de `tmemCreate` (`crash.txt`, pc_elf `0x1a1abc8`).
  - O homebrew loader carrega o próximo NRO **no mesmo processo**. A pilha principal (a do processo) e os mapeamentos `svcMapMemory` da primeira execução continuam lá: as páginas de heap usadas como origem ficam inacessíveis e o layout não muda. Recarregar não serve; só um processo novo resolve.
  - **Histórico dos logs 63–108:** a pilha cai em qualquer ponto de 0 a 2 GB. O jogo inicia se alguma faixa comporta o pool (1426 MB) ou a arena do motor (1090 MB). Assim, só pilhas entre ~920 e ~1120 MB (~10%) impedem o início.
  - **Correção:**
    - a recarga foi removida;
    - `lazy_mem_pool_fits()` também aceita a arena;
    - num layout ruim, a tela pede para fechar o jogo pelo HOME e abrir de novo, e o log registra o motivo.
- **Log 110 (`.logs/eightyeighth`, foto após trocar o idioma):**
  - **Os textos trocaram certo** ("OPÇÕES", "CONFIGURAÇÕES DE JOGO", com acentos), confirmando o `DenseSum`.
  - **O defeito visível é outro:** o fundo da tela de opções tem riscos horizontais e o painel vermelho sai borrado/duplicado. Provável cadeia de desfoque do fundo (alvos 512x288/256x192/128x128, que nos dumps têm lixo fora da área escrita), não o idioma.
  - **Captura por botão:** segurar **L+R+ZL+ZR** chama `gpu_capture` → `gow3_dk_capture`. O frame seguinte tem cada draw no trace e todos os alvos de cor em `rtdump/`, sem precisar saber o número do frame.
- **Log 111 (`.logs/eightyninth`, captura por botão depois de trocar o idioma):**
  - O dump (frame 1307) mostra **o rosto do Kratos sem cicatrizes, pálido, com a tatuagem vermelha atravessada na horizontal na altura da boca**: textura com coordenadas/orientação erradas, como o usuário relatou ("barba sólida", "texturas de lado"). Antes da troca (log 104) estava certo.
  - Suspeita: o cache de vértices/índices (`SampleSum` esparso) ou o de texturas mantêm dados velhos depois que o jogo reorganiza a memória ao recarregar o `R_LANG`.
  - **O trace saiu vazio:** entre os dois presents capturados o jogo não enviou draws (apresenta duas vezes seguidas às vezes). Agora o trace dura até ter draws (`g_traced_draws`) e registra os buffers de vértices e índices com o endereço do jogo e se vieram do cache ou do anel.
- **Log 112 (`.logs/ninetieth`, M: captura antes e depois da troca de idioma; N: `no_vertex_cache`):**
  - N mantém o defeito, então não é o cache de vértices.
  - No trace de M, os mesmos draws (mesmos programas e contagens) usam, depois da troca, **todas as texturas do Kratos 128 KB abaixo** (ex.: `0x35dede9200` → `0x35dedc9200`; também as de 512 e 256). O jogo compacta a memória ao recarregar `R_LANG` (os pacotes têm tamanhos diferentes), movendo texturas **e shaders**.
  - **Causa:** `GetProgram` identificava o programa só pelos endereços de VS e PS. Outro shader que caísse no endereço antigo usava a tradução errada (atributos/UVs de outro material: "texturas de lado", "barba sólida").
  - **Correção:** `ProgramKey::code`, hash do código GCN de cada estágio até o `s_endpgm` (`ShaderCode`, memorizado por endereço uma vez por frame). Um shader movido ou trocado ganha seu próprio programa.
- **Log 113 (`.logs/ninetyfirst`, NRO `42e9dab1`):** o rosto segue estragado depois da troca de idioma.
  - **Nenhum programa novo foi criado** depois da troca: os shaders não mudaram de código, então a chave por endereço não era a causa. A chave com hash fica, por segurança.
  - Não houve dispatches extras, e o `DMA_DATA` já roda na CPU: a compactação das texturas é feita pela CPU do jogo.
  - **Diagnóstico:** na captura por botão, cada textura de 512 px ou mais usada no frame é decodificada de novo da memória do jogo (`rtdump/f<frame>_tex_<endereço>_<w>x<h>_<data>_<num>.bin`). `tools/texcapture_to_png.py` converte para PNG (BC1/BC3 via cabeçalho DDS, RGBA8, R8). Se a textura recém-decodificada estiver certa, o problema é o cache; se vier errada, a memória nos novos endereços está errada.
- **Log 114 (`.logs/ninetysecond`, captura depois da troca de idioma):** as 51 texturas de 512 px ou mais, **decodificadas de novo da memória do jogo**, saem em faixas horizontais embaralhadas (macro-tiles fora do lugar). Ou seja, o problema não é o cache: ou o detiling depende do novo endereço, ou os bytes nos novos endereços não são a textura inteira.
  - Pela regra do shadPS4 (`GetBankSwizzle`: bits 12–15 do endereço com `alt_tile_mode`; pipe nos bits 8–10), um deslocamento de 0x20000 não muda o layout. Uma cópia linear deveria preservar a imagem.
  - **Captura agora também grava os bytes crus** (`f<frame>_raw_<endereço>_t<tiling>.bin`, até 1 MB), para comparar a mesma textura antes e depois da troca.
- **Log 115 (`.logs/ninetythird`, captura antes e depois com bytes crus):**
  - **A memória não se moveu:** nos endereços capturados nas duas vezes, os 88.122 blocos de 256 B estão idênticos. O jogo reescreveu os T# do Kratos 0x20000 abaixo, mas só ~10% dos blocos (10.772 de 99.832) aparecem deslocados. Parece uma compactação incremental que parou.
  - Não há aliases de memória direta (cada `MapDirect` tem endereço físico próprio), e o jogo não importa `sceGnmDingDong`/filas de compute.
  - **Achados:**
    - `gow3_dk_dispatch` **não executa compute shaders** (só procura fast clears). Uma cópia/compactação feita por compute nunca acontece; os 2 dispatches por frame do menu também são descartados.
    - O PM4 `0x48` (`EVENT_WRITE_EOS`, o sinal de fim de compute) era ignorado. Agora grava o valor de fence (comando 2), como o `SignalFence` do shadPS4.
  - **Diagnóstico:**
    - cada compute shader distinto vai uma vez ao log (`[GNM] compute N`: endereço, grupos, threads, 16 user data, código até o `s_endpgm`);
    - os `DMA_DATA` (40 primeiros + grandes) e os opcodes PM4 ignorados (uma vez cada) também vão ao log.
    - No Eden: ignorados NOP, `0x3c` WAIT_REG_MEM, `0x58` ACQUIRE_MEM, `0x20`; 3 compute shaders no início (processamento de imagem, não cópia).
- **Log 116 (`.logs/ninetyfourth`):** na troca de idioma aparece o **compute 2** (`CS 0x2459800f00`, 128x1x1 grupos de 8x8).
  - **Desmontado à mão, é o kernel de cópia de imagem do jogo:**
    - `s_buffer_load` de `{dst x, dst y, src x, src y, largura, altura}` do V# em `s[12:15]`;
    - `image_load_mip` do T# de origem (`s[4:11]`);
    - `s_load_dwordx8` do T# de destino pelo ponteiro `s[2:3]`;
    - `image_store`.
  - As imagens são vistas lineares (tiling 8) de texels de 16 bytes (1024x8 = 128 KB): **o jogo move a memória de GPU com esse kernel**, e o deko3d não executa compute.
  - **Correção (`hle_gnm.c`, `emulate_copy_kernel`):**
    - o kernel é reconhecido pelo código (28 dwords) e executado na CPU (`memmove` por linha);
    - aceita imagens lineares; outras são relatadas no log;
    - a contagem aparece no watchdog (`copias_compute`).
  - **No Eden** o mesmo kernel roda dezenas de vezes **ao carregar a fase** (`POS050`/`POSSKYBOX`; ex.: 4096x72 texels, 4,7 MB). As texturas da gameplay também eram lidas de onde a cópia nunca chegou: **causa provável das listras e cores misturadas da gameplay** desde o começo.
- **Log 117 (`.logs/ninetyfifth`, NRO `f34e91e7`):**
  - **Menu e troca de idioma corretos.**
  - **Gameplay com texturas corretas** (sem as listras): a cópia por compute era a causa.
  - **Problemas restantes:**
    - cena escura (clara só no QTE de apertar ○);
    - ~3 fps;
    - queda de desempenho ao trocar o idioma.
  - **Desempenho:** a fase "texturas" dos draws gastava 35–39 ms por frame, por causa do `DenseSum` em todas as ~700 texturas a cada frame (regressão do log 107). Agora `SampleSum` roda a cada frame e o `DenseSum` em rodízio (`DenseCheckFrames` = 64, por endereço).
  - **Escuridão:** os compute shaders que ainda não rodavam foram decodificados com um decodificador mínimo de acessos à memória (o LLVM 21 não desmonta GFX6/7):
    - compute 1: 1x1x6 grupos de 8x8, `image_store` numa imagem tirada de um ponteiro, sem ler texturas (um cubemap 8x8x6 a partir de constantes);
    - compute 2: 8x4 grupos, `image_get_resinfo` + `image_store` (uma tabela de 64x32).
    - São a luz ambiente/céu da cena; sem eles as imagens ficam vazias.
  - **Compute no deko3d (`Dispatch`):**
    - o kernel é traduzido pelo shadPS4 (`HwStage::Compute`), passa pelo UAM (`Gow3UamCompute`, cache DKSH) uma vez, de forma síncrona;
    - buffers e texturas usam os mesmos binds dos estágios gráficos (`BindStageTextures`);
    - as imagens de escrita viram alvos com `UsageLoadStore` no endereço do jogo, e os draws que amostram esse endereço os encontram;
    - `dkCmdBufDispatchCompute` com `COMPUTE_DIM_X/Y/Z`, que `hle_gnm` agora preenche.
    - Ainda não: imagens com camadas (cubos: o compute 1 é relatado e pulado), kernels que escrevem buffers (relatados), dispatch indireto.
    - `dk_no_compute` volta ao comportamento antigo.
- **Log 118 (`.logs/ninetysixth`):** a fase "texturas" caiu de 35–39 ms para 5 ms por frame (rodízio do `DenseSum`). A gameplay segue escura, igual com `dk_no_compute`.
  - **Nenhum compute rodou de fato:**
    - o compute 1 (cubo 8x8x6, RGBA8) foi pulado ("camadas 6");
    - o compute 2 (`0x5696be3000`, tabela 64x32) **falhou no UAM** ("Shader failed to compile").
    - A escuridão pode não vir deles.
  - **Diagnóstico:**
    - uma falha de compilação de compute grava `glsl/dk_c<n>_cs_falhou.glsl` com o erro completo do UAM (até 2000 caracteres);
    - o próximo passo é uma captura L+R+ZL+ZR na gameplay escura, para achar a passada que escurece.
- **Log 119 (`.logs/ninetyseventh`, capturas por botão num frame escuro (3612) e num claro (4327)):**
  - **A cena iluminada está normal** nos dois (alvos sRGB `0x7b723f0000`/`0x7b72bf0000`). O **escurecimento vem da composição final**, que lê a imagem 3D do compute 2: uma **LUT de correção de cor** (`image3D`, `imageStore` com componentes invertidos). Sem ela, as cores vão para quase preto.
  - **O compute 2 falhava no UAM:**
    - o SPIRV-Cross emula *subgroup ballot* (as máscaras VCC/EXEC do shadPS4) com extensões que o UAM não tem;
    - o UAM anuncia `ARB_shader_ballot` sem int64;
    - `packUint2x32` exige int64.
  - **Correções em `AdaptForUam`:**
    - o `#error` vira um fallback por invocação (`subgroupBallot(v)` = bit próprio; máscaras Eq/Le = bit 0, Lt/Gt = 0), que equivale a cada thread seguir a própria condição;
    - os blocos ARB ficam desligados com o fallback;
    - `unpackUint2x32(packUint2x32(x))` → `x`.
    - O GLSL do log compila no UAM do PC (`out/uam_host/uam -s comp`, 22,5 KB de DKSH).
  - **Imagens de compute com camadas/3D (`ComputeImage`, `g_compute_images`):**
    - cada T# de escrita vira uma `DkImage` com `UsageLoadStore` (2D, 2DArray ou 3D) no endereço do jogo, com descritor de load/store (`AddImageDescriptor(view, true)`);
    - `BindStageTextures` amostra essas imagens pelo endereço, com o tipo pedido (cubo sobre o 2DArray de 6 camadas, 3D, 2D) e a seleção de canais do T#.
    - O cubo do compute 1 agora também roda.
- **Log 120 (`.logs/ninetyeighth`):** os dois compute rodam (5.174 dispatches):
  - compute 1 cria quatro cubos 8x8x6 RGBA8;
  - compute 2 cria duas imagens 3D 64x32x16 RGBA16F.
  - **A gameplay continua escura** (as cutscenes com personagens ficam claras).
  - **O trace do log 119 mostra:** a imagem 3D 64x32 (seleção `7654`, `k4` = Tex3D) é amostrada por **116 draws do frame**, não só pela composição: é a grade de iluminação ambiente do cenário. O cubo 8x8 (`k1`…) também aparece.
  - **Diagnóstico:**
    - o trace marca `(compute)` quando a textura vem de uma `ComputeImage`;
    - a captura grava as imagens de compute (`rtdump/f<frame>_cimg_<endereço>_<w>x<h>x<d>_fmt<f>.bin`), para ver se a tabela está preenchida.
- **Log 121 (`.logs/ninetyninth`, captura na gameplay escura):**
  - Os draws usam as imagens de compute (trace `(compute)`: cubos 8x8 em 154+154 draws, a 3D 64x32 em 67+67).
  - **Conteúdo:**
    - **a 3D 64x32x16 RGBA16F está preenchida** (máx. 0,60/0,15/0,11/0,09; média 0,29/0,11/0,08/0,06);
    - **os cubos 8x8x6 RGBA8 do compute 1 saem pretos**: RGB = 0 em tudo, alpha constante 4/255.
  - A luz ambiente do cenário fica zerada; as cutscenes com personagens usam outra luz e ficam claras.
  - O compute 1 lê as constantes por `s_load` a partir do ponteiro dos user data (`ReadConst`). O shadPS4 achata essas leituras no flatbuf (`RefreshFlatBuf`, o andador de SRT x86 rodando no `xbyak_interp`). Suspeita: o flatbuf/`ReadConst` chega com zeros no compute.
  - Próximo: `dump_glsl` para ver `dk_c001_cs.glsl`.
- **Log 122 (`.logs/hundredth`, `dump_glsl`):** o GLSL do compute 1 (`dk_c001_cs.glsl`) lê as 18 constantes de luz do flatbuf (`cs_buf54.data[16..33]`). A saída é RGBM (`alpha = floor(min(255, 0.25*max*255 + 1))*4/255`). O alpha 4/255 observado só sai com **todas as constantes em zero**.
  - O andador de SRT do shadPS4 usa só `mov/add/sub/imul/shl/shr/neg/dec/cmp/cmova/cmovb/push/pop/ret`, todos no `xbyak_interp`. Suspeita: a memória apontada pelos user data já está zerada no dispatch (escrita depois, ou escrita pela GPU).
  - **Diagnóstico:** os 6 primeiros dispatches de cada compute registram os user data 0–3, o `flat[16..35]` e 20 dwords da memória apontada (`[deko3d] compute N constantes`).
- **Log 123 (`.logs/hundredfirst`):**
  - **compute 2:** memória apontada com valores (matrizes, posições), e o flatbuf igual a ela.
  - **compute 1:** a memória em `0x41e63f09f0`/`0x41e54720c0` (dados embutidos nos command buffers) **está zerada no dispatch**. O andador funciona; os dados ainda não estavam lá.
  - **Causa:** o PM4 `0x3c` **WAIT_REG_MEM era ignorado**. O jogo deixa espaço no command buffer, os WorkerThreads da CPU calculam a luz ambiente depois e liberam a GPU por um rótulo. Sem a espera, o compute rodava antes e lia zeros.
  - **Correção (`hle_gnm.c`):** WAIT_REG_MEM em memória (funções 0–6, máscara, referência) é esperado no thread que processa o PM4, com polling de 50 µs e limite de 250 ms. Esperas longas e estouros vão ao log; os contadores aparecem no watchdog (`esperas=N(esgotadas M)`).
  - **No Eden:** 9.213 esperas, nenhuma esgotada, liberadas em 4–20 ms (rótulo `+0x28` da região de stack, função `!=`: o ritmo de frames do jogo), e a gameplay foi alcançada.
- **Log 124 (`.logs/hundredsecond`):** continua escuro.
  - As constantes do compute 1 seguem zeradas na memória no dispatch. As esperas WAIT_REG_MEM (3.195, nenhuma esgotada) são todas do rótulo de ritmo de frames (`+0x28`), não dessas constantes.
  - **Descartados:**
    - `WRITE_DATA`: nenhum no Eden (agora o destino 1, memória síncrona, também é escrito, e cada tipo de destino vai ao log);
    - shaders que gravam buffers: nenhum dos 732 GLSL do log 122 tem SSBO sem `readonly`.
  - **Hipótese:** a CPU escreve as constantes **depois** do submit, contando com o atraso da GPU do PS4. Os dispatches com constantes zeradas guardam o ponteiro, e 3 frames depois a memória é relida (`[deko3d] compute N constantes K frames depois`). As constantes também vão ao log a cada 1000 dispatches (gameplay).
  - **Contador de FPS na tela** (o Tesla não aparece por cima do jogo):
    - "FPS x.x Nms" no canto superior esquerdo, com glifos 5x7 desenhados na CPU numa imagem 96x9, copiada e ampliada 3x no frame;
    - atualiza a cada 0,5 s;
    - `no_fps` esconde.
  - **Pedido de pré-carregamento de shaders:** o cache DKSH já evita o UAM. O custo restante é a tradução GCN→GLSL (~170 ms), que depende dos descritores do draw. A solução é guardar a tradução (o shadPS4 tem `Info::Serialize`); fica como próximo trabalho de desempenho.
- **Log 125 (`.logs/hundredthird`):**
  - **FPS na tela** (contador novo): ~17 no menu. Na gameplay, 0–0,5 com picos de 1–10 s por frame no começo (fila de shaders) e 5–6 depois de 2–3 minutos. Meta do usuário: 25 estáveis.
  - **As constantes do compute 1 seguem zeradas mesmo 3 frames depois:** o jogo realmente manda zeros. O cubo não é a causa da escuridão; a hipótese de escrita atrasada estava errada.
  - **Causa da escuridão:**
    - no trace do frame escuro do log 119, o draw #6956 (programa 104, composição final) lê a cena (`0x7b723f0000`, alvo **RGBA8 sRGB**) por um T# **`fmt10/0` (RGBA8 UNORM)**;
    - o port amostrava o alvo no formato do próprio alvo, linearizando o sRGB, e a saída ficava ≈ cena^2,2 (0,1–0,2 → 0,003; 0,85 → 0,5);
    - a profundidade linear R32F do mesmo draw está correta (16–64 no cenário, 10.010 no céu).
  - **Correção:** ao amostrar um alvo, a view usa o formato do T# quando ele difere e tem o mesmo tamanho de texel (`TextureFormat`), inclusive na cópia de feedback. Isso vale para sRGB↔UNORM e outras reinterpretações, como o hardware do PS4.
  - **Desempenho:** por frame, 57 ms de gravação na CPU (vértices 15,5, buffers 9,8, programas 8,1, texturas 7,9) e 76 ms esperando a GPU no present. **Tempo de GPU medido** com `DkCounter_Timestamp` no início e no fim de cada slot (`gow3_dk_gpu_time`, no "GPU x ms" do `[GPU TEMPO]`).
- **Log 126 (`.logs/hundredfourth`):** **a escuridão sumiu** (foto: gameplay com iluminação e texturas corretas), confirmando a correção sRGB/UNORM do log 125.
  - **FPS:** 5–7 na gameplay depois de 2–3 minutos; antes disso, imagem "espaguetificada" pela fila de tradução de shaders.
  - **Primeiros tempos de GPU medidos:** 48–61 ms por frame. Gravação na CPU de 24–57 ms (cai à medida que os caches enchem). Núcleos 64–87% ocupados; `brbDriver` (áudio) com 16–22%.
  - **Plano para 25 FPS:**
    1. cache de tradução de shaders com pré-carregamento na tela de verificação;
    2. GPU: substituir o agendamento seguro (cada acesso à memória espera tudo) por esperas só nas dependências reais, e rever passadas caras;
    3. CPU do port: sobrepor a gravação ao jogo e cortar trabalho por draw;
    4. áudio.
- **Etapa 1 do plano: cache de tradução de shaders (`sdmc:/switch/gow3/tcache.bin`).**
  - **Gravação:** cada programa traduzido e compilado (`Settled` → `SaveCachedProgram`) grava:
    - o `InfoPersistent` em bytes (as listas são `static_vector`, inline, como no cache do shadPS4), o flatbuf e o bytecode do andador de SRT;
    - a `RuntimeInfo`, os `Bindings`, as unidades de textura/imagem, as saídas do VS, as unidades do `FindSamplerUnits`, os `InputKind`, o fetch shader, o `draw_block`/`has` e os hashes dos módulos DKSH (`CompileJob::module_hash`).
  - **Chave:** o hash do código GCN de VS e PS (`ShaderCode`, estável entre execuções), os formatos dos alvos e `rect`.
  - **Uso (`TryCachedProgram`, no `GetProgram` antes de enfileirar):** vale se a `RuntimeInfo` de VS/PS (`Gow3::RuntimeInfoFor`, exposta de `gow3_shader.cpp`) for idêntica à do draw e a `Specialization` recalculada bater. Então os módulos são carregados (`LoadModule` → `LoadShader`) na hora, sem fila.
  - **Pré-carregamento:** a thread de compilação lê do SD, antes de qualquer job, os módulos de todos os registros (`PreloadModules`), enquanto o jogo faz a tela de verificação e o boot. `LoadModule` consulta essa memória primeiro.
  - **Versão:** o arquivo começa com "GTC1" + hash dos tamanhos das estruturas, `UamVersion` e nível de agendamento; se não bater, recomeça. Registros cortados no fim são descartados.
  - `no_tcache` desliga. O log mostra "cache de traducao: N programas" na abertura e "programa X do cache de traducao em Y ms".
- **Log 127 (`.logs/hundredfifth`, 1: cache vazio; 2: cache cheio):** **o cache de tradução funcionou.**
  - **Execução 2:**
    - 400 programas no arquivo e 802 módulos listados; 551 lidos em 13,7 s (4,1 MB) durante o boot;
    - ~95% dos programas vieram do cache em 0 ms (250 do cache, 13 traduzidos);
    - a gameplay aparece desde o início, com ~3 FPS a mais na fase.
    - GPU de 54–68 ms por frame (igual).
  - **Direitos autorais (pergunta do usuário):** `tcache.bin` e `dksh/` são derivados dos shaders do jogo e não devem ser distribuídos; cada usuário gera os seus jogando. O NRO, que contém o eboot recompilado, é o ponto mais sensível: um lançamento público deve distribuir o runtime e as ferramentas, com o usuário gerando o NRO do próprio dump.
  - **Melhorias anotadas:**
    - módulos dentro do `tcache.bin` (uma leitura só, em vez de 551 arquivos);
    - primeira execução menos travada: tradução em mais núcleos, prioridade aos shaders visíveis, substituto simples enquanto traduz.
- **Etapa 2 do plano (GPU), medição:**
  - **Timestamps por passada:** `MarkPass` grava um `DkCounter_Timestamp` a cada troca de alvos (`BindTargets`) e em volta de cada dispatch, até 2000 por frame em blocos de 32 KB por slot. Depois da fence do slot, o tempo até o próximo carimbo é somado à passada (alvo, tamanho, formato, MRT/profundidade) com sua contagem de draws.
  - A cada 300 frames o log mostra `[deko3d] GPU por passada`: as 16 mais caras, em ms/frame.
  - **`dk_scale`** (arquivo com um número de 0,25 a 1): escala de renderização, para medir quanto da GPU depende da resolução.
- **Log 128 (`.logs/hundredsixth`, A: escala 0,5; B: `dk_scale` 0,375):**
  - **FPS:** A dá 16 no menu e 5–7 na gameplay; B dá 26 no menu e 7–10 na gameplay.
  - **GPU por passada (A):**
    - **35 ms na passada principal da cena** (960x544 sRGB + profundidade, ~500–570 draws);
    - 4,5 ms num alvo 512x288 com profundidade (~540 draws);
    - sombras: 2,4 ms em 1024² e 2,1 ms em 960x576 (~570 draws cada);
    - o resto menos de 4 ms cada. Total ~65 ms.
  - **B:** passada principal com 27–33 ms. **44% menos pixels quase não a muda:** o custo é por draw (~70 µs), não por pixel. As sombras têm o mesmo número de draws e custam 15x menos.
  - Nenhum draw da passada principal faz cópia de feedback (trace do log 119).
  - **Suspeito: o agendamento seguro nível 2.** Cada acesso à memória espera tudo antes dele e a instrução seguinte espera por ele: as leituras do VS (matrizes de ossos) e do PS (~9 texturas) ficam serializadas.
  - **Diferença entre o agendador do UAM e o do Mesa 26 (`~/Projetos/IA_NSP/nxvk`):** no fim de um bloco, o UAM tomava como "próxima instrução" a entrada do **bloco seguinte na memória** (`bbArray[i+1]`), mesmo quando o bloco termina em desvio. Assim podia emparelhar (dual issue) e calcular o atraso de barreira contra a instrução errada. É exatamente uma corrida dentro do shader, só em shaders com desvios.
  - **Portado do Mesa 26:**
    - `next = NULL` quando o bloco tem mais de um sucessor ou na aresta de volta;
    - dual issue nunca entre blocos;
    - o ciclo extra de barreira quando a próxima instrução está em outro bloco;
    - a ordem do Mesa (decide o dual issue antes do atraso de barreira, com `delay == MIN`).
    - As proteções do UAM ficaram: nada de pares encadeados nem par quando há stall devido.
  - Os 120 VS/PS do dump do log 122 compilam com `GOW3_UAM_SAFE=0` no UAM do PC.
  - **Caches:** os módulos e o `tcache.bin` do nível 2 (padrão) foram mantidos. Os outros níveis entram com `SchedRevision` no hash e usam `tcache_s<nível>.bin`.
  - **Próximo:** `dk_unsafe_sched` (nível 0, só o agendamento do UAM corrigido) no console, para medir a GPU e ver se as falhas de página voltam.
- **Log 129 (`.logs/hundredseventh`, A: nível 2; B: `dk_unsafe_sched` = nível 0 com o agendador corrigido):**
  - **B rodou ~5 mil frames sem nenhum erro de GPU.** A correção de fronteira de bloco portada do Mesa 26 parece ter eliminado a corrida que obrigava ao agendamento seguro.
  - **Mas a GPU ficou igual** (59–64 ms; passada principal 33,5 ms): o agendamento seguro **não era** o custo. O carregamento lento de B foi a recompilação de todos os módulos (cache novo).
  - **Registradores (os 728 VS/PS do log 122 compilados no PC e lidos do cabeçalho DKSH):**
    - VS: média 39,5, máximo 78;
    - PS: média 33,6, mas **5 com 227–255 registradores** e 2 com spill (`dk_p008`/`p068`). Os `p057`–`p059` (~50 draws por frame no log 101) são filtros de 25 amostras: o SPIRV-Cross deixa as 25 leituras (com decodificação sRGB manual) vivas até a soma final.
  - **Medição:**
    - na captura L+R+ZL+ZR, cada draw do frame recebe um timestamp e o log mostra `GPU por programa no frame capturado` (os 30 mais caros, com registradores de VS/PS e spill);
    - `DkshCost` lê `num_gprs`/`per_warp_scratch_sz` do DKSH carregado.
- **Log 130 (`.logs/hundredeighth`, captura com timestamp por draw):** frame capturado com 131,9 ms (os carimbos pesam), mas a distribuição é clara:
  - **programa 200: 110,7 ms em 65 draws** (~1,7 ms por draw; VS 58 registradores, PS 36);
  - todo o resto: menos de 4 ms por programa.
  - O programa 200 desenha geometria do cenário na passada principal (`0x396b1f0000`):
    - profundidade `EQUAL` sem escrita (vira LEQUAL) sobre a pré-passada `0x396d1d0000`;
    - 5 texturas: BC3/BC1 de 1024 e 512, mais o alvo 1920x1080 `0x3973ad0000`, provavelmente o buffer de luz;
    - 42 a 1566 vértices por draw.
  - O custo está no **pixel**, não nos vértices. Nenhum PS de 5 samplers do dump tem laço.
  - **Hipótese:** sem early-Z (o UAM só marca `early_fragment_tests` quando o shader declara), os pixels escondidos são sombreados antes do teste de profundidade.
  - **Medição:** no frame capturado, os carimbos usam `DkCounter_SamplesPassed` (palavra 0 = amostras, palavra 1 = tempo), e o log lista os 25 draws mais lentos com programa, vértices e amostras que passaram no teste de profundidade.
- **Log 131 (`.logs/hundredninth`):** o "programa 187" teve 135 ms em 5 draws, mas seus draws individuais levam no máximo 186 µs. **O tempo do último carimbo até o fim do frame (apresentação, overlay, cópias da captura) era creditado ao último programa** (o "programa 200" do log 130 era o mesmo artefato).
  - Somando os draws do frame capturado: **~16–20 ms de desenho**.
  - Os mais lentos são passadas de tela cheia de 0,5–0,7 ms (518.400 amostras = 960x540) e draws de cenário de 100–330 µs, alguns com **0 amostras** (escondidos) que ainda custam tempo.
  - **Correção da medição:** carimbo "apresentacao" antes de `dkQueueAcquireImage` e "copias da captura" antes do dump, para separar desenho de apresentação/espera no relatório `GPU por passada`.
- **Log 132 (`.logs/hundredtenth`):** a apresentação nem aparece entre as 16 passadas mais caras. **A passada principal é cara de verdade: 34–41 ms para 620–680 draws.**
  - A "contradição" da captura do log 131 vinha do limite de 2000 carimbos (o frame tem ~1700 draws mais as passadas): a passada principal caía no intervalo final. Agora são 8000 carimbos em 128 KB por slot.
  - Nos draws de cenário medidos, ~16 mil amostras em ~220 µs dão ~70 Mpixels/s, lento demais.
  - **Causa provável:** 123 de 364 PS usam `discard` (teste alfa da vegetação). Com `discard` a GPU testa a profundidade depois do shader e sombreia todas as camadas escondidas. A passada principal desenha com `EQUAL`/LEQUAL **sem escrita** sobre a pré-passada.
  - **Correção:** `LoadEarlyVariant` carrega cada PS uma segunda vez com `DkshProgramHeader::frag.early_fragment_tests` (offset 25 do cabeçalho do programa) ligado. Os draws com profundidade testada sem escrita e sem stencil usam essa variante: o resultado é o mesmo e os pixels escondidos não são sombreados. `dk_no_early_z` desliga.
- **Log 133 (`.logs/hundredeleventh`, early-Z):** a vegetação ficou correta, mas **a passada principal não mudou** (25–35 ms para 444–674 draws). O early-Z fica (é correto e não custa nada), mas não era o gargalo.
  - Até aqui, a passada principal (~55 µs por draw) não reage a resolução, agendamento seguro nem early-Z.
  - **Suspeito: as leituras de constantes.** O shadPS4 desta árvore declara todo buffer do jogo como `StorageBuffer`, e o UAM emite as leituras globais como **`LD` genérico desde o log 85** (troca feita na caça às falhas, que vinham do agendador). No Maxwell o `LD` genérico não usa o L1: cada leitura de constante vai ao L2.
  - **Opção `dk_ldg`:** `gow3_uam_set_ldg` (exportado em `build_switch.py`; `GOW3_UAM_LDG` no PC) faz o UAM emitir `LDG` (cache L1/textura, o emissor original do UAM). Os módulos ganham bit próprio no `SourceHash` e o cache de tradução usa `tcache_s2_ldg.bin`. Os 40 VS/PS de teste compilam com `LDG` no UAM do PC e geram código diferente.
- **Log 134 (`.logs/hundredtwelfth`, `dk_ldg`):**
  - A passada principal foi para **30,7 ms** (de ~34): ganho pequeno, o `LDG` não é o gargalo. Continua opcional.
  - **Os dois crashes:** `abort` em `glsl_type::std140_base_alignment` ← `lower_buffer_access::setup_buffer_access`, dentro do front-end do UAM. Com o cache novo do `dk_ldg`, o UAM compilava em **duas threads ao mesmo tempo**: a de compilação e a da GPU (os compute, compilados na hora). O compilador do Mesa 19 tem estado global.
  - **Correção:** `g_uam_lock` em volta de todo `gow3_uam_compile` (`BuildModule`, `VerifyModule`).
  - **Pipeline de apresentação:** o CPU esperava ~77 ms no present para ~60 ms de GPU.
    - O `dkQueueAcquireImage` vinha **antes** do envio do frame: a espera pela imagem da tela segurava a cena inteira.
    - Agora a lista da cena é enviada antes da aquisição, e o blit/overlay ficam numa última lista.
    - A troca usa **3 imagens** (`SwapImages`) em vez de 2.
- **Log 135 (`.logs/hundredthirteenth`, cena enviada antes da aquisição + 3 imagens):** a impressão foi de "mais travado em geral, melhor em alguns trechos". Present segue em 82–90 ms na gameplay com "GPU" de 62–67 ms; sem erros de GPU.
  - **Conclusão:** o `DkCounter_Timestamp` é gravado quando o processador de comandos chega ao carimbo (início do pipeline), não quando o trabalho anterior termina. Os "60 ms" eram tempo de emissão; a execução real deve passar de ~100 ms por frame, coerente com o ganho de ~40% de FPS da escala 0,375 (log 128).
  - **Medição exata:** `dk_gpu_prof` põe uma barreira completa antes de cada carimbo (passadas e fim do frame), para medir execução real por passada (mais lento só durante a medição).
- **Log 136 (`.logs/hundredfourtheenth`, `dk_gpu_prof`):** com barreira antes de cada carimbo, os números são quase os mesmos:
  - passada principal 36–42 ms (597–685 draws), total 65–74 ms;
  - present 84 ms (inclui a espera pela imagem da tela, agora depois da cena).
  - Os carimbos já eram próximos da execução real.
  - A escala 0,375 tirou só ~15% da passada principal: o custo deve estar nos vértices (skinning, cenário), já que as sombras desenham a mesma geometria com VS simples em 2–3 ms.
  - **Teste `dk_ps_trivial`:** todo PS é trocado, no bind, por um único shader que escreve branco (compilado uma vez, sem recompilar programas). O que sobra na passada principal é custo de vértices e rasterização.

## Log 137 (hundredfifhteenth: dk_gpu_prof + dk_ps_trivial)
- Passada principal 15-17 ms com PS trivial (36-42 ms com os PS reais); frame 23-29 ms (65-74). PS ~60% do custo, VS+raster ~40%.
- Causa provavel comum: constantes lidas palavra a palavra de SSBOs (LD global via L2 + clamp por acesso); p154 VS faz 91 leituras por vertice.

## Constantes como uniform buffers (NRO d81bb034)
- `ConvertToUbo`: buffers read-only (nao Flatbuf/especiais) com V# <= 64 KB viram blocos std140 `vec4/uvec4 data[4096]` no binding 2+i, acesso `data[i>>2][i&3]`, sem clamp (LDC fora do limite = 0).
- Mascara por estagio entra na especializacao (`ProgramSpec`); `BindStageBuffers` liga o UBO e deixa o slot SSBO com o buffer zero. Upload reserva a cauda ate 256 bytes.
- Versao do tcache trocada (formato 2): o cache de traducao e reconstruido.
- Host UAM: 728/728 shaders do dump hundredth compilam; codigo 21% menor (5.77 MB -> 4.53 MB).
- `dk_no_ubo` desliga.

## Log 138 (hundredsixteeth: UBO d81bb034 e dk_no_ubo)
- Com UBO: GPU 37,5 ms/frame (passada principal 17 ms, 617 draws); com dk_no_ubo: 61 ms (31 ms, 437 draws). Mas o Kratos e varios objetos sumiram.
- Causa (envydis no `-r` do UAM): `data[i>>2][i&3]` com indice dinamico vira `ld c4[addr & ~0xf]`; o caminho TGSI do UAM enderessa UBO indireto por vec4 e descarta o componente (toda leitura pegava o .x).
- Correcao: `gow3u_pick(data[i>>2], i&3)` com `mix(.., bvec)` (sem desvios: 4 LDC + icmp). 728/728 compilam. Formato do tcache 3. NRO 4798cc2d.
- dk_no_ubo com objetos faltando: primeira execucao com o cache refeito (217593 draws sem programa), esperado.

## Log 139 (117_hundredseventeeth, NRO 4798cc2d; pastas de .logs renomeadas para NNN_nome)
- 1a execucao (cache refeito) e pos_cache. Sem falhas de GPU.
- pos_cache, gameplay com ~500-640 draws na passada principal: 25-28 ms (log 137: 36-42 ms); GPU total 50-53 ms/frame (antes 65-74).
- Agora o limite e a CPU: por frame submit 37-48 ms + esperando o jogo 45-85 ms (GPU 50 ms em paralelo). Proxima etapa: CPU (gravacao: vertices 13-16 ms, buffers 7-9, texturas 7-8, programa 6-8).

## Etapa 3 (CPU), parte 1 (NRO seguinte ao 4798cc2d)
- PERFIL do log 139: SceFiosIO 18-21% das amostras em `svcSendSyncRequest` (addr2line de pc_elf 0x19bfca4): o fread segurava a thread do host; as outras threads guest daquele nucleo paravam durante cada leitura do SD.
- `hle_offload` (hle_thread.c): leituras (k_read/k_pread) rodam numa thread de IO (nucleo 2, prio 0x2B); a thread guest espera fora do nucleo (wait_change) e o host roda outras. `hle_sleep_ns` no lugar do svcSleepThread da fila cheia da GPU. Watchdog: `leituras_io`. Eden: ~3000 leituras, gameplay normal.
- Faixa colorida embaixo da tela: o blit de apresentacao usava a altura alinhada do alvo (544 = 1088/2); agora usa o tamanho do video out (1080 * escala).
- Log 140 (118_, NRO 4e65d2fd): tela vazia. O tamanho registrado do video out vem errado (32x14) e o recorte usava ele (7 linhas). Agora 16:9 pela largura do alvo (960 -> 540). NRO 3d7d2a58.
- Mesmo log: menu 23-25 fps (antes ~17); SceFiosIO sumiu do PERFIL (3065 leituras pela thread de IO); menu: submit 7 ms, esperando o jogo 30 ms, GPU 22 ms.
- Log 141 (119_, NRO 3d7d2a58): gameplay 10-11 fps (frame ~90-110 ms: submit 23-41 + esperando o jogo 50-77; GPU 30-40 ms). PERFIL: ocioso 9%, brbDriver 22%, main 14%, workers ~50%; top-64 so cobre ~20% das amostras; svcArbitrateLock 6.7% (hosts parados numa trava).
- Instrumentacao (NRO 926ca462): `perfil.txt` no SD com todas as amostras (thread, pc_elf, hits) a cada 30 s -> `tools/perfil_funcoes.py perfil.txt out/symbols/<md5 nro>.txt`; watchdog com `esperas_trava` (ms/s parados na trava HLE) e nomes dos imports mais chamados.

## Log 142 (120_, NRO 926ca462): perfil completo
- tools/perfil_funcoes.py nas janelas de gameplay: f_0x1e08c0 15,6% (workers, vetorial), f_0x1e3aa0 4,7%, svcArbitrateLock 4,6%, f_0x214ef0 4,1%, x64_dispatch 3,4%; brbDriver 19,5% espalhado (f_0x2a7840, f_0x2a5730, RunImdct). Espera na trava HLE 24-58 ms/s.
- Causa geral: o codigo traduzido mantem os registradores x86 em X64Ctx; com escritas na memoria guest por ponteiros (aliasing), cada instrucao carrega e grava o ctx.
- `scripts/promote_regs.py` (chamado por recompile_all.py; originais em out/game_orig): GPRs, flags e image_base viram locais por funcao; spill (so dos escritos) antes de x64_dispatch/x64_unimpl/spin yield/return, reload depois; flags nao gravadas em chamadas; chamada final com placeholder (bug da 1a versao: um segundo spill depois da chamada sobrescrevia o rax do chamado -> travou no Eden). 7879/8642 funcoes; funcoes com chamadas demais (>1 a cada 6 instrucoes) ficam como estavam.
- Vetores (X64Vec, union de 32 bytes) NAO promovidos: o GCC deixa a union na pilha (0x1e08c0 com 11% mais acessos a memoria). Proximo passo: tipos vetoriais nativos no simd.py.
- Eden: gameplay normal. Nomes dos imports no watchdog corrigidos (copia da tabela).

## Log 143 (121_, NRO c94a1213): +1 a +3 fps com a promocao de GPRs
- Gameplay: em trechos a GPU (44-49 ms) voltou a limitar (present 31-40 ms). Perfil: f_0x1e08c0 subiu para 21,9% (o resto ficou mais rapido).

## Vetores promovidos (NRO 4f3ed805)
- convert_vectors em promote_regs.py: registradores XMM como locais nativas de 128 bits (xv128, tipos xv_<lane> e XV_<lane>() em x64simd.h); temporarios a/b/m lidos por cast, r com o tipo da pista que grava; funcoes com AVX-256 (indices/lacos acima de 16 bytes, xv_load/store de 32, &ctx->vec) ou r gravado com dois tipos ficam no contexto. Spill: xv_ctx_st (zera os 128 bits altos). 7700 convertidas, 179 mantidas.
- f_0x1e08c0: 8645 -> 6487 instrucoes, 5714 -> 2517 acessos a memoria; f_0x1fbbc0 -43% de acessos.
- O travamento no Eden "da conversao" era outra coisa: a copia dos nomes dos imports com malloc no hle_registry_init congelava o boot no Eden (ate o codigo original travava). Agora em .bss. Cuidado: scripts/test_with_eden.sh copia o NRO testado para out/switch_release (a bissecao sobrescreveu o release).
- Eden: gameplay normal; ocioso 24-26% (antes 14-18%), brbDriver 6% (antes 9-15%).
- Log 144 (122_, NRO 4f3ed805, vetores): no Switch o jogo entrou na abertura/POS050 antes dos creditos e voltou ao menu; menu com camera longe e Kratos andando, sem sair do menu. No Eden (auto_press) a ordem foi normal.
- Hipotese principal: com os registradores em locais o GCC fundiu ~11800 mult+soma em FMA (arredondamento diferente do SSE). `-ffp-contract=off` no Makefile do switch (sobram 1596 FMAs: fma() explicitas/libm).
- Builds para o teste (out/builds): A d63f1bd6 = vetores sem FMA (release); B fb4600a9 = so inteiros sem FMA (out/switch_release/alternativo_B). Eden: ambos ate a gameplay; A 8100 frames em 150 s, B 5400.
- Log 145 (123_): A (vetores, sem FMA) repetiu o menu quebrado; B (so GPRs) ok, mesmo FPS. FMA nao era a causa.
- tools/promote_diff (harness.c + run.py, no container gow3-uam-build): cada funcao promovida contra a original no host, do mesmo estado aleatorio (registradores, memoria em arena fixa + paginas mapeadas sob demanda na falha), compara chamadas, memoria e registradores (flags nao: mortas em call/ret).
- Achado: f_0xf840 grava qword 0 e dword rdx em [rsp-8] e le o qword; com strict aliasing o GCC subiu a leitura acima do store (uint32* vs uint64*) e leu 0. O codigo traduzido precisa de -fno-strict-aliasing (agora no Makefile). Efeito no codigo promovido: nulo (0x1e08c0 2561 acessos).
- Com a flag: 7641 funcoes promovidas (incl. game_025 com -no-pie no harness), 0 diferencas. NRO A2 98a854db no release (vetores + GPRs + sem FMA + sem strict aliasing); B fb4600a9 em alternativo_B.
- Log 146 (124_, A2 98a854db): sem problemas no jogo; FPS parecido. Agora o jogo espera a thread de render: CPU ~50% ociosa, esperando o jogo 0 ms; por frame submit 41-44 ms + present 62-92 ms; GPU 50-56 ms (passada principal 28 ms, 650 draws). Gravacao e GPU nao se sobrepoem como deveriam (esperado ~55 ms por frame, visto ~130).
- NRO 9c134da6: tempos da apresentacao no [GPU TEMPO] (aquisicao, espera do frame anterior, present) e flag dk_swap0 (swap interval 0).
- Log 147 (125_ sem/com dk_swap0): a apresentacao e toda espera da fence do frame anterior (43-81 ms); aquisicao 0,1 ms, present 0,2 ms; dk_swap0 sem efeito real (sem tearing).
- Causa da conta nao fechar: DkCounter_Timestamp e o contador cru do timer da GPU; no X1 ns = count * 625/384 (NVN). Todos os tempos de GPU desde o log 128 estavam 39% abaixo: "GPU 49 ms" ~ 80 ms reais, igual a espera da CPU. A GPU e o gargalo (passada principal ~46 ms reais). GpuNs() nos relatorios. NRO f5782090.
- Proximo: resolucao interna (dk_scale 0,375 = 720x405) + upscale melhor que o blit linear (FSR1/EASU), e custo de shader.
- Log 148 (126_): tempos reais. Padrao 960x544: GPU 79-87 ms, passada principal 44,2 ms (492 draws). dk_scale 0,375 (720x408): GPU 71 ms, passada principal 43,8 ms (494 draws): a passada principal NAO escala com a resolucao (~90 us de GPU por draw). Menu 33 fps, gameplay 10-12 com a escala. Usuario: combinar shaders mais baratos + upscaling.
- NRO def26388: contadores por frame no [GPU TEMPO] (draws, vertices, copias de alvo, texturas carregadas, trocas de shader, barreiras de codigo) para achar o custo fixo por draw.
- Log 149 (127_, escala 0,375): GPU 70-73 ms; por frame 1900 draws, 1,7 milhao de vertices, 2 copias de alvo, ~0 texturas, 0 barreiras de codigo, 1900 trocas de shader (BindShaders em todo draw).
- NRO def26388: BindShaders so quando o programa muda; um frame a cada 600 medido draw a draw sem barreiras (GPU por programa / draws mais lentos no log).
- Log 149 (127_, escala 0,375): GPU 70-73 ms; por frame 1900 draws, 1,7 milhao de vertices, 2 copias de alvo, ~0 texturas, 0 barreiras de codigo, 1900 trocas de shader (BindShaders em todo draw).
- NRO ecf5b13b: BindShaders so quando o programa muda; um frame a cada 600 medido draw a draw sem barreiras (GPU por programa / draws mais lentos no log).
- Log 150 (128_): com BindShaders deduplicado (1900 -> ~350 trocas/frame) GPU 52-70 ms (antes 70-73). Medicao por programa (com stamps por draw, inflada): personagens (prog 168/175/157/112/170, VS 57 regs) no topo; prog 63 VS 134 regs (476 draws, sombras?); pos-processamento p8 (PS 255 regs + 4,6 KB spill) e p56 (227 regs).
- Cena de apertar bolinha (Kratos + tronco) a 10 fps sem conseguir passar: o jogo le o controle 1x por frame; a 10 fps toques rapidos se perdiam. hle_pad: thread lendo a cada 4 ms, scePadRead devolve o historico desde a ultima leitura, ReadState/leitura de 1 amostra mostra botao tocado desde a ultima leitura. NRO 3f4d8bc0 (Eden ok).
- tools/ubo_regs.py: UBO (pick) nao aumentou registradores de forma relevante (39,1 -> 40,6, 656 shaders).
- Container gow3-spirv (spirv-tools, glslang, spirv-cross): GLSL -> SPIR-V -> spirv-opt -O -> GLSL -> UAM nos 728 shaders sem falha; codigo -7,5%; VS de personagem 58 -> 44 regs. PS pesados (filtros com 33-50 texturas) nao mudam: todas as leituras no inicio (como o GCN), registradores no teto.
- Log 151 (129_): cena do tronco ainda nao passa; 9,8 fps / 101 ms. Eden: o jogo usa so scePadReadState (1 amostra) -> historico do scePadRead nao ajuda. Agora cada toque vira uma borda (solto -> apertado) nas leituras seguintes; maximo de toques contados = leituras/2. Log das leituras por segundo. NRO ef408d5c.
- Log 152 (130_): cena do tronco passou (bordas de toque; jogo le 4-9x/s). QTEs do mini chefe sempre quadrado: os call sites do import 45 (rand) tratam o retorno como erro (<0), o jogo deve usar RNG proprio; nada alterado. Area nova (POS200, Titan): submit 90-186 ms com fases dos draws ~30 ms; shaders novos ate 33 s na fila (UAM ate 2,5 s), anel de upload cheio 54x, copias por compute 386->499 numa janela, WAIT_REG_MEM 10-20 ms cada.
- NRO 738508a7: [GPU TEMPO] fora dos draws: copias na CPU (ms, MB) e esperas pelo jogo por frame.
- Log 153 (131_): crash na thread de render em SrtWalkerRun (via Specialization) lendo 0xfac01ffc7ff durante o carregamento de POS300 (user data apontando memoria liberada). Leituras/escritas do walker agora conferidas com gow3_guest_readable (cache por thread). Copias na CPU e esperas pelo jogo ~0 ms: nao sao a causa das travadas.
- SpartanPort (third_party/SpartanPort_ref, clone de github.com/FelipePrado0/SpartanPort, 3.0.0+): aplicado
  - #813: WorkerThreads com prioridade baixa no agendador (host escolhe outra thread pronta primeiro; preempcao periodica de thread normal so cede a outra normal; ponto de giro cede a qualquer uma). Eden: main 13-16% -> 23-25% das amostras.
  - graphics_hook.h: scripts/game_patches.py (antes da promocao, chamado pelo recompile_all): sombras (f_0x1b01e0, rsi=0) e motion blur (je em 0x16af5e) com chaves no SD gfx_sem_sombras / gfx_sem_motion_blur. Bloom fica para depois (texto dos menus passa por ele).
- NRO 9e50a7a3.
- Log 154 (132_): normal (prioridade das workers): GPU 53-58 ms, ~1800 draws, esperando o jogo 37-45 ms; melhora leve percebida. Sem sombras e motion blur: GPU 27-32 ms, 600-730 draws (as sombras eram ~1100 draws), submit 18-68 ms e esperando o jogo 21-57 ms: agora a CPU limita. Usuario: algumas cenas estranhas sem sombra e estouro de branco em algumas, mas bem mais leve; motion blur imperceptivel na resolucao baixa. Os dois desligados por padrao (gfx_com_sombras / gfx_com_motion_blur religam). NRO 346cccf3.
- Pedido: pre-compilacao estilo RPCS3. Os shaders GCN estao nos WADs do usuario (cabecalho OrbShdr: POS050 986, R_PERM 390, R_FX 384; 418 WADs, 22 GB), mas a traducao depende do estado do draw (par VS+PS, fetch shader/formatos de vertice, formatos dos alvos, especializacao) que nao esta nos arquivos: compilar "o jogo todo" no inicio exigiria traduzir por estagio com estados presumidos (pesquisa futura).
- Feito agora (NRO 9f131849): variantes de programa traduzidas na thread de compilacao (antes 70-370 ms cada na thread de GPU: as travadas de area nova), com refazer sincrono se a especializacao sair diferente (dk_sync_variants = modo antigo); contador no canto mostra o pre-carregamento do cache (SH nn%) e depois a fila de compilacao (SH +n).
- Log 155 (133_, gow3.log baixado pelo MTP): area nova com SH +32 quase constante; 176 programas novos + 115 variantes; UAM mediana 2,3 s por programa (media 1,8 s, max 3,1 s; ja era ~2 s no log 105), fila ate 73 s; abort() (std::terminate) com heap livre caindo a 24 MB: provavel bad_alloc com a fila cheia (cada job com copia de Regs ~200 KB).
- Usuario: so Switch, sem ferramenta externa; ideia de tela de carregamento que pre-compila. Conta: POS050 tem 986 shaders, ~1 s cada no Switch = ~16 min por fase -> so viavel com compilacao muito mais barata e menos programas.
- Perfil do UAM (gprof, 60 shaders): espalhado; glsl_to_tgsi copy_propagate 16%, resto em passes do GLSL IR e no nv50. Host: 36 s para 728 shaders. GOW3_UAM_FAST 1 (uma passada do otimizador GLSL, GLSLOptimizeConservatively): 26,5 s, mesmo tamanho/registradores; 2 (+ sem copy_propagate do TGSI): 25,3 s, +1 reg. Com spirv-opt -O antes: 25,2 s (modo 0) / 20,2 s (modo 1); GLSL 16,2 -> 14,0 MB.
- NRO 4035669a: modo 1 por padrao no UAM do Switch; copia de Regs do job liberada logo apos a traducao.
- Log 156 (134_): passou do ponto do crash anterior, novo abort() (std::terminate) depois; heap livre ~300 MB ate 330 s, cai para 17-30 MB a partir de ~600 s (492 programas, 81 MB de texturas, tcache.bin de 20 MB inteiro na RAM). Area depois do mini chefe quase toda branca (com sombras desligadas: testar gfx_com_sombras).
- As notas de operator new / throw (switch_new.cpp) nunca chegavam ao log no deko3d (gow3_render_note usa o log do renderer GL): gpu_gl.c agora chama gow3_render_set_log no modo deko3d. std::set_terminate registra tipo e what() da excecao. Linha "[deko3d] memoria" a cada 600 frames. NRO c47a8ae9.
- Plano do usuario: so Switch; pre-carregamento progressivo a cada inicializacao (~1 h de jogo, ate o 1o chefe), objetivo final desempenho razoavel sem overclock.
- Log 157 (135_ com/sem sombra): area branca igual com sombras; faixa branca/azul no rodape nos dois. Crash: "2--0001 dkMemBlockCreate initialization failure" (anotacao do usuario); heap livre cai em degraus (301 -> 132 MB com 340 -> 342 programas), ~45-54 MB no fim; tcache 19,5 MB na RAM, texturas 57-78 MB.
- Hipotese do branco: alvos de 408 linhas com 405 desenhadas (escala 0,375) e blocos do deko3d nao zerados: as linhas restantes com lixo, lidas por blur/exposicao. MakeBlock agora aloca o armazenamento (aligned_alloc), zera e faz flush da cache; sem memoria libera texturas (EvictTexturesForMemory, com espera da fila) e devolve nulo em vez do erro fatal do deko3d. DestroyBlock libera o armazenamento. NRO 0401de82.
- Log 158 (136_, 3 capturas; a 3a sem memoria: o fallback liberou 39 MB de texturas e mesmo assim caiu gravando os dumps): linhas de baixo dos alvos agora zeradas (o zeramento funciona), mas a faixa continua; flashes de luz no rosto do Kratos no menu. Cena normal em 674dbf0000; composicao 674d3f0000 estourada (prog 93: profundidade + cena + volume 3D 64x32x16 do compute 2, que tem gba=0,5 fixo).
- SpartanPort docs/upscaler.md: "1x1 R16G16F exposure (read by the CPU every frame)". No trace: alvo 0x674bc02c00 (fmt 16_16 float, criado 128x64) desenhado com viewport 1x1. Nossos alvos nunca voltam para a memoria do jogo: a CPU le exposicao velha. Readback: alvos de cor desenhados com viewport <= 2x2 tem o texel (0,0) copiado (GPU -> buffer CPU-uncached por slot -> memoria do jogo depois da fence). dk_no_readback desliga. NRO d4bfda10.
- SpartanPort tambem corrige inteiros interpolados (NVIDIA sem baricentricas: 0.99999994 truncado vira 0, objetos piscando): passe de 68 linhas, portavel; adiado (mexe na traducao e invalidaria o cache).
- Log 159 (137_): readback ativo (alvo 0x31df002c00, 4 bytes por frame); area branca agora "pulsa" (aparece e volta a ficar branca); menu igual; balanco com R1 bugado (vai e volta, FPS some, teleporta); novo "dkMemBlockCreate: initialization failure" com 239 MB de heap livre e 1225 texturas residentes: limite de blocos/mapeamentos, nao de heap.
- Pool de texturas: texturas ate 8 MB suballocadas em blocos de 16 MB (first-fit com fusao, liberacao adiada 2 frames; EvictTexturesForMemory libera tudo apos esperar a fila). dk_readback_sync (teste): espera o frame no fim e aplica o readback na hora (1 frame a menos de latencia). NRO 012eb762.
- Log 160 (138_ normal/sync): sync a 0,5 fps (a espera da fence sem dkQueueFlush caia no timeout de 2 s a cada frame). Normal: pulsar continua; balanco do QTE bugado; abort por std::bad_alloc com 12 MB de heap livre (pool de texturas resolveu o limite de blocos). A memoria do jogo sob demanda sai do heap: 616 -> 826 MB ao carregar POS200 (heap 306 -> 60 MB), e a arena de 1090 MB do motor nao cabia na regiao de stack (veio inteira do heap). hbl.nsp do cartao: system resource 0 (svcMapPhysicalMemory indisponivel).
- Reservas que nao cabem na regiao de stack vao para a regiao ASLR como memoria de codigo: cada bloco de 2 MB do heap com svcMapProcessCodeMemory + svcSetProcessMemoryPermission(RW) no handle do proprio processo (o do hbloader). Autoteste no inicio (commit manual + uma falta real, com linha no log antes); sdmc:/switch/gow3/sem_aslr_sob_demanda desliga. Eden: sem handle (o caminho fica desligado); com o truque do hbloader para pegar o handle (thread + sessao) o Eden passou a ver a regiao de stack como nao mapeada e nao entrega data aborts ao programa: removido.
- Comandos por slot 24 -> 8 MB (maximo visto 5,4 MB). Pressao de memoria: com heap < 72 MB o orcamento de texturas desce 16 MB por vez ate 48 MB e blocos vazios do pool sao liberados. Linha de memoria com blocos do pool e orcamento. Readback: serie de 24 valores (r/g) a cada 600 frames no log; dk_readback_sync com flush.
- Passo do motor (f_0x1ef9e0, achado pelo setter do SpartanPort em 0x1efe10: taxa 0x3cdc80 = 59,94, arredondada 0x1a77f30): modo variavel ativo (0x3cdcc0 & 3 == 1), sem suavizacao (0x1a77f34 = 0): cada frame avanca os quadros decorridos a 59,94 limitado a [1, 4] (rodata 0x35dca8 = 400 %, 0x35dcac = 4,0); abaixo de 15 fps o jogo fica lento. A ~10 fps a fisica anda 67 ms por frame (suspeito do balanco). game_patches.py le o limite de g_engine_step; sdmc:/switch/gow3/motor_passo_max (1-4) muda; [MOTOR] no watchdog. Eden: dt 16-64 ms. NRO b0f6968d.
- Log 161 (139_ normal/passo3/sync): memoria resolvida (autoteste ASLR ok, arena de 1090 MB sob demanda, heap livre ~810-870 MB, 1166 s sem crash). passo 3: balanco ainda bugado e lento; sync: pulsar continua (a latencia do readback nao e a causa). Serie do readback: valores iguais por 24 frames alternando com saltos de ate 50x frame a frame (a propria medicao oscila). Usuario: texto do icone do bau e das orbes so aparece depois de apertar.
- Achados: (1) fila de compilacao FIFO de 34 programas, UAM ~1,2 s cada, traducao feita quando o job saia da fila (ate 24 s depois): quase todo programa novo saia com outros descritores e virava variante (segunda compilacao); "sem programa" 423 -> 186 mil draws em ~2000 frames. (2) anel de upload de 40 MB cheio 49-77x: os draws seguintes do frame (HUD, gravado por ultimo) descartados ("nao suportados" 3721). (3) verificacao densa das texturas a cada 64 frames (~5 s a 12 fps), e uma reescrita vista sem espaco para recarregar ficava mais 64 frames sem ser vista.
- NRO 621917eb: thread de traducao propria (nucleo 2, prioridade 0x2A) traduz cada job assim que pedido; fila do UAM por ultimo pedido (frame) e depois pelo menor GLSL; log de cada programa com espera da traducao/UAM, frames pedido/ultimo pedido; contador de primeiros programas com descritores diferentes. Anel de upload 64 MB com contabilidade por tipo (buffers, texturas, vertices, indices, push) no estouro e a cada 300 frames. Texturas pequenas sem compressao (<= 1 MB) com verificacao densa a cada 4 frames, as ja vistas reescritas a cada frame, recarga adiada marcada como pendente; contadores no log. L+R+ZL+ZR tambem grava [MARCA] com os programas esperando, upload e texturas pendentes. Eden nao usa o deko3d (sem teste do renderer la).
- Log 162 (140_, 6 capturas): textos do bau/orbes normais, QTE do balanco passou; texto embaixo do icone R1 ainda nao aparece. Fila de compilacao vazia quase sempre, anel de upload max 36 MB de 64, nenhum draw descartado. Capturas brancas: cadeia da exposicao (prog 6-10: cena 1920x1080 RGBA8 -> 6686b10000 960x540 -> 6687308000 320x270 -> 40x45 -> 8x9 -> 1x1 0x6675c02c00 lido pela CPU), alvos RG16F reduzidos a 0,375: nivel 40x45 com picos (0,006 ao lado de 1,3; media 0,115) e 8x9/1x1 ~0,018 (10x abaixo): as amostras ficam dentro de 1-2 texels, cada nivel vira amostra pontual -> exposicao alta demais e variando com a camera (branco e pulsar). (tools/rtdump_to_png.py le fmt 47 como RGBA8 sRGB.)
- NRO b7179f44: alvos RG16F em tamanho cheio (dk_lum_escalada = antigo); sdmc:/switch/gow3/fps.csv uma linha por segundo (fps, ms medio/pior, frames >50/>100 ms, GPU ms, fila, heap) e [FPS] no log a cada 10 s.
- Log 163 (141_): exposicao normal (cenas brancas resolvidas). fps.csv ok (9-21 fps; captura trava ~44 s gravando). Anel de upload chegou a 63,6 de 64 MB (vertices 57 MB num frame). Bau: "R1" aparece, "Segurar" nao: 9 quads do prog 214 com atlas de fonte 0x3189bf5e00 256x256 Format8 (sel 0,0,0,R) sao desenhados; atlas nao entrou na captura (so >= 512). Arena: rastro e portao preto com a metade de cima mostrando frames antigos: pre-passada de profundidade (prog 13, 236 draws) ok, mas a passada de cor (EQUAL -> LEQUAL, sem escrita, progs 592/618...) falha quase toda; so o que nao passa pela pre-passada aparece.
- NRO 13bb1e06: draws EQUAL sobre a pre-passada com depth bias -16 (slope -1) em direcao a camera (sdmc:/switch/gow3/dk_bias_equal = outro valor, 0 desliga; contador no log). Captura tambem grava texturas sem compressao de 64+ por lado; trace mostra por textura [cache fN igual/DIFERENTE/pendente].
- Log 164 (142_ normal/256): bias 256 deixa coisas pretas na arena (excessivo); 16 e o padrao. Heap livre minimo ~770 MB (cai de 2000 para ~800 conforme a memoria do jogo sob demanda chega a 1144 MB; sem vazamento aparente). Atlas da fonte (0x23b37f5e00 256x256 R8, campo de distancia) correto e igual no cache; o texto "Segurar" (prog 215, 9 quads de 6 vertices nao indexados, vb st48) passa so ~81 amostras por draw.
- NRO 627e6ee5: trace com formato e 1o elemento de cada atributo de vertice (marca NAO SUPORTADO); captura lista os draws pequenos (<= 12 vertices) em ordem com as amostras.
- Log 165 (143_): R1 "Segurar" confere com o PS4 (nao era bug). Bau branco, entidade invisivel, arena preta e menu vazio: texturas 94-95 MB de um orcamento de 96 MB (1476 residentes) com heap livre ~760 MB; captura da arena com 484 texturas placeholder (recusadas pelo orcamento quando todas estao em uso no frame).
- NRO b0f199f6: orcamento de texturas 192 MB por padrao, cresce 32 MB por vez ate 512 MB quando ha recusas e o heap tem > 320 MB livres (desce como antes abaixo de 72 MB); contadores de recusadas e despejadas no log.

## Log 144 (build b0f199f6): texturas faltando NAO sao o orcamento

- 0 texturas recusadas pelo orcamento (192 MB, 81 MB usados). O diagnostico do log 143 (orcamento) estava errado.
- Captura f9547 (menu de pausa vazio): os T# apontam para 0x270xxxx00..0x28dxxxx00, sem memoria mapeada. Lidos como
  word0 = deslocamento em bytes (39-42.5 MB), cabem no POS250.WAD (fSize 43.8 MB), carregado 40 s antes. Parecem T#
  do arquivo NAO relocados (word0 = deslocamento cru) sobre os descritores do menu.
- Captura f11044 (inimigo preto): 884 draws com T# de endereco 0, 1x1, fmt 10 (descritor nulo do jogo: textura nao carregada).
- Hipotese: leitura de arquivo direto na memoria sob demanda (pilha/ASLR como codigo) recusada pelo IPC do FS e
  devolvida curta sem log (so leituras >= 4 MB eram registradas).
- Build 7c3c6dd3: read_job refaz a leitura recusada por um buffer de heap de 1 MB e registra
  "[FILE] leitura direta recusada"; erros de leitura de qualquer tamanho registrados; leituras de WAD >= 64 KB
  com destino ("[FILE] WAD ..."); na captura, "[deko3d] T# sem memoria" com as 8 palavras e o endereco onde o
  draw achou o T# (busca de 64 KB a partir dos ponteiros do user data).
- Tambem notado: os videos alocam 24 x 4 MB de memoria direta a cada abertura e o HLE nunca devolve (fisico monotono).

## Log 145 (build 7c3c6dd3)

- Nenhuma leitura recusada ("leitura direta recusada" 0, "ERRO de leitura" 0): a hipotese de leitura
  curta em memoria sob demanda caiu.
- LoadWadSizeData le /app0/EXEC/DEV/LOCALWADS.DCS (vem no pacote do PS4, entao e o comportamento
  normal): orcamentos por WAD (R_Hero vram 4 MB, Shell vram 3 MB). O printf "was" sai estranho por bug
  do proprio jogo (argumentos float/int), nao do HLE.
- A captura f9886 (escalada) tem 97% das texturas carregadas; 439 vinculos com T# nulo (endereco 0,
  1x1) sao a textura nula do jogo para unidades sem uso, nao falha. Apenas 3 T# 2048x2048 com
  w0 = 0x408de104/0x4090e19a/0x40920c78 (bit 0x40000000, provavel textura em streaming ainda nao
  carregada), fora do user data.
- Stubs sem implementacao: munmap (UqDGjXA5yUM) e sceKernelReleaseDirectMemory (MBuItvba6z8), chamados
  ao fim dos videos.
- Build 505ba68d: T# ruim procurado em toda a memoria sob demanda mapeada (lazy_mem_search) e cada
  copia nomeada pela leitura de WAD que a escreveu (anel de 8192 leituras, hle_file_describe_addr).
  T# nulo deixou de ser registrado.

## Log 146 (build 505ba68d)

- Bau: depende do angulo (normal de outro angulo), nao e textura. Menu: ok quando aberto cedo.
- 19 T# ruins, todos com w0 = 0x40xxxxxx (0x409dfbd900..0x40ae469800), 1024/2048 BC. Os mesmos
  enderecos (0x408de10400 etc.) aparecem nos logs 145 e 146 com layouts de memoria diferentes:
  sao constantes, nao ponteiros. Nao estao em nenhum WAD (nem o padrao w1..w3 dos T#).
- A busca de 16 bytes em toda memoria sob demanda nao achou nada: o SharpFetch do shadPS4 monta o T#
  palavra por palavra (flatbuf/imediatos), entao as palavras nao precisam estar juntas na memoria.
- Build 98ca3482: SrtWalkerTrace (xbyak_interp.cpp) refaz o walker registrando o endereco de origem de cada
  dword; o log mostra de onde veio cada palavra do T# (udN, imediato, [endereco]), se mudou, os ud,
  a memoria em volta e a leitura de WAD que a escreveu.

## Log 147 (build 98ca3482) — causa das texturas pretas

- Os T# ruins mudaram (0x2560410400...) mas com o MESMO deslocamento para todos em relacao ao log 146
  (0x1b2da00000): base de outra sessao + offset. O trace mostrou "flatN?": o walker nao escreveu
  nenhuma palavra.
- Causa: o gerador de bytecode do SRT walker (switch/gpulib/shim/xbyak/xbyak.h) tinha um buffer fixo
  de 4 MB (~100 mil instrucoes). O warm-up do cache registra todos os walkers; cheio, db() nao
  copiava e o handle apontava para zeros (OP_RET, walker vazio) ou para alem do fim do buffer.
  Sem walker, o flattened_ud_buf ficava com a copia gravada no cache de shaders (ponteiros e T# da
  sessao que gravou), dai T# de enderecos fixos entre execucoes ate o cache ser regravado.
- Build d130d589: CodeGenerator em blocos (novo bloco quando o programa nao cabe; reserve() antes de
  getCurr em RegisterWalkerCode e GenerateSrtProgram; ultimo slot de cada bloco sempre OP_RET) e
  GetStage zera o flattened_ud_buf vindo do cache alem dos 16 ud.
- Bau: depende do angulo, nao e textura (pendente).

## Log 148 (build d130d589)

- 0 "T# sem memoria": os T# velhos do cache sumiram (correcao do walker confirmada). Apareceu uma tela
  de loading nova perto da arena.
- Arena ainda preta: agora os mesmos draws (t0/t2/t3, antes 0x40.. 2048x2048) recebem o T# nulo do
  jogo (endereco 0, 1x1 fmt10; 3126 vinculos no frame f10067 contra 439 no log 145). t1 (512x512) ok.
  Ou seja, o jogo nao carregou as texturas grandes da arena (POS400?).
- Build 462d46d2: na captura, cada T# nulo distinto por origem e registrado ("T# nulo ...") com a
  origem de cada palavra, a memoria em volta e a leitura de WAD que escreveu ali (max 16 por frame).

## Log 150 (build 417d017d)

- O T# nulo da arena vem de um estagio com "walker 0 bytes, flat 56 dw": user data por ponteiro sem
  walker. Sao registros do cache de traducao gravados enquanto o buffer do walker estava cheio (antes
  de d130d589): o walker saiu com 0 bytes e ficou assim no cache para sempre. Os mesmos estagios
  leem V# (constantes de luz/exposicao) do flat buffer: explica a iluminacao errada no mesmo trecho.
- Build 52cd6f6e: GetStage recusa registro com flattened_bufsize_dw > 16 e sem walker (recompila) e
  SaveCachedProgram nao grava programa nessa condicao; contagem "registros sem walker recusados" no
  log do cache.

## Log 151 (build 52cd6f6e) e build e779dc34

- Fase carregou e avancou: 412 registros de cache sem SRT walker recusados e recompilados; 0 "T# nulo",
  0 "T# sem memoria". Entidade, arena e iluminacao do trecho corrigidas.
- Gaia: textura vermelha na primeira passada, certa na segunda (recompilacao unica dos shaders recusados).
- Tela de SAVE: `gow3gpu_choice_begin` era stub no Switch ("SaveDataDialog list (Load game): no window,
  cancelled"). Build e779dc34: `switch/source/ui_choice.c` desenha a lista (fonte compartilhada do console
  via pl + FreeType) num painel 760x450 blitado por `DrawChoiceOverlay`; o jogo le controle neutro enquanto
  aberta (`hle_pad_ui_focus`); B escolhe, A volta, cima/baixo movem. Log: linhas "[UI] ...".
- Pendentes: bau (sem textura de longe, normal de perto: suspeita de LOD/mip ou malha LOD com outra
  textura; o sampler ignora lod_bias/min_lod/max_lod), reflexo de luz da janela (igual ao do menu),
  desempenho.

### Reflexo de luz (rtdump do log 151, frames 9545/10999) e build a9068ee5
- A cadeia de bloom/raios de luz: cena 0x3304600000 (T# 1920x1080, guardada 720x408) -> prog 46 -> 0x3301db0000
  (T# 960x540, guardada 384x216 a 0.375) -> prog 47 -> 0x3301ff0000 -> prog 48 -> 0x3301db -> prog 49 ->
  0x3302230000 (480x270, sem reducao) -> prog 50 (PS 227 regs, ~3.5 ms/frame) -> 0x33022d0000 -> prog 53 (soma).
  As coordenadas vem em pixels (a1 = 0,-540...): sampler nao normalizado, e o shadPS4 divide pelo textureSize.
- O frame final aparece estourado (f9546, quase branco) ou com uma copia borrada e ampliada da cena (f11000).
- O gow3_ss devolvia tamanho guardado / escala = superficie inteira (1024x576), nao o T# (960x540): coordenadas
  curtas ~6%. Build a9068ee5: textureSize = guardado * .zw / .xy (o tamanho do T#). Pode nao ser a causa toda: o
  rtdump so mostra o estado no fim do frame (a cadeia roda 2x por frame). Proximo: dump_glsl dos prog 46-53/78-81.

## Log 152 (build a9068ee5) e build 10b52ef8
- Save: lista "Load game" e "Save game" abertas e escolhidas ([UI] no log). Funciona.
- Luz: mesma. A cadeia e um bloom em piramide: 46 bright-pass 1920->960, 47/48 blur, 49 reduz (480, 240, 120),
  50/51/52 blur, 53 amplia e soma (120->240->480->960), 54 compoe na cena. Coordenadas em pixels do source
  (sampler nao normalizado). Os niveis 120x67 (superficie 128x128) eram lidos com textureSize 128x128: v ate
  67/128 = metade -> a imagem ampliada ~2x na vertical, somada em cada nivel (o "reflexo").
- Por que a9068ee5 nao mudou nada: o cache de traducao guarda o hash do modulo UAM compilado; um registro do cache
  nao passa de novo pelo pos-processamento do GLSL. Build 10b52ef8: versao do cache 4 (tudo retraduzido 1x).
- Gaia: textura ainda errada ao entrar; sem T# nulo/recusado no log; falta captura.

## Log 153 (build 10b52ef8) e build 72455a6f

- Bloom/reflexo: corrigido (confirmado pelo usuario na arena; a luz da janela agora aparece certa).
- Gaia (captura f9020): os 25 programas da Gaia (299-323) amostram so tres enderecos, 0x5aac3bb800,
  0x5aac467000 e 0x5aac4bd400, com T# de formatos e tamanhos diferentes no mesmo draw (BC3 2048x2048,
  BC1 2048x2048, BC1 1024x1024, BC3 512x1024, ...). Os bytes nesses enderecos sao blocos BC3 (normal
  maps DXT5nm laranja); lidos como BC1 viram as listras vermelhas. As faixas (700 KB, 350 KB) cabem em
  texturas bem menores que os T# dizem: parecem T# de reserva do jogo (texturas que nao chegaram) ou T#
  lidos do lugar errado. Cache "igual" desde f7857: a memoria nunca foi reescrita depois.
- 72455a6f: diagnostico. Um endereco amostrado com formato/tamanho diferente no mesmo frame passa a ter
  cada T# descrito na captura ("T# com formatos diferentes no frame"): palavras, base/ultimo nivel,
  min_lod, tile, pitch, de onde cada dword veio (ud / imediato / endereco do walker) e o arquivo WAD
  que escreveu esse endereco.
- f12660/f12661 sao da sessao que travou (Atmosphere) durante a captura do bau; um alvo 1920x1088
  ficou com 0 bytes. rtdump_to_png.py agora pula arquivos incompletos.

## Log 154 e build 4204ce41: Video Arena

- Diagnostico de 72455a6f: os T# da Gaia sao do proprio jogo (tabelas por draw em 0x4742..., copias
  no material em 0x202d4...): o jogo da a varias texturas o mesmo endereco (tres texturas de reserva)
  com o formato e tamanho de cada uma. E o "Texture Corruption Fix" do cuesta4: a Video Arena de
  1,25 GiB (u64 em IMG+0x3cd918, 0x50000000) enche e as texturas que nao cabem ficam com as de
  reserva. O pool que o jogo mapeia e arena + 0x9200000 (0x1a0e39: AllocDirect len = [0x3cd918] + r12).
- main.c: patch_video_arena acha a assinatura (20 bytes) na imagem e grava o tamanho; padrao 1792 MB,
  sdmc:/switch/gow3/video_arena_mb (1280-2304) muda. lazy_mem_set_pool_size acompanha o pool. So a parte
  tocada ocupa memoria (heap livre minimo no log 154: 1218 MB).
- Explosao de luz no Olimpo (relato do video): ainda sem captura.

## Log 155 (4204ce41) e build b31b0f07

- Gaia: textura certa com a Video Arena de 1792 MB (confirmado).
- "Bugou" no fim: heap de 574 MB para 38 MB em tres cinematicas (PSDNXDEATH, PSDNDEATH, BALCONYBREAK).
  Cada uma mapeia ~24 blocos de 4 MB (MapDirect pequeno = guest_heap_alloc) e nada voltava:
  sceKernelReleaseDirectMemory / munmap nao tinham implementacao. b31b0f07 registra os mapeamentos
  do heap (dmap_add) e devolve no munmap/ReleaseFlexible (por endereco) e no ReleaseDirectMemory
  (por fisico), so blocos inteiros dentro do intervalo; imports achados pelo simbolo (runtime_symbol).
  Log: "[MEM] import N (...) devolve memoria" e "[MEM] ReleaseDirect/Munmap ...: N blocos devolvidos".
- Luz estourada (f11852, f31482): a cadeia de exposicao (prog 7/8/9/10 nesta sessao, alvos
  1920x1088 RG16F sem escala, 320x270 -> 40x45 -> 8x9 -> 1x1 em 0x...602c00, lido pela CPU) da um
  valor final que nao bate com a media/max do 8x9 do dump; a leitura salta 0,08 -> 2,5 entre quadros.
  Falta o GLSL do prog 10 desta sessao (estava no cache). Pendente.

## Log 156 (b31b0f07) e build e3e914cd

- Memoria: ReleaseDirectMemory (import 234) devolve; 50 liberacoes, heap livre estavel ~1,5 GB. Cena bugada passou.
- Hades (HDS100), agua nao aparece: anel de upload cheio em 279 frames, vertices ~57-59 MB por frame,
  milhoes de envios omitidos. Os draws pediam ~182 KB cada: partes de um mesmo buffer ate o fim.
  e3e914cd: UploadShared reaproveita, no mesmo frame, uma faixa de vertices/indices contida numa ja
  enviada (g_frame_spans, por inicio; deslocamento multiplo de 4).
- Area nova: fase "programa" ate 111 ms por frame (1435 draws esperando programa), 0,5-11 fps.
  Obstaculo "como o QTE que voltava": provavelmente o passo do motor a baixo fps (4 quadros por frame).

## Log 157 (e3e914cd) e build 823d38e8

- Agua ainda ausente: anel cheio em 546 frames. Captura f4753: 759 faixas de vertices DISTINTAS (~229 KB
  cada, 70 MB) pelo anel: nao sao repeticoes, e geometria demais para o cache de vertices de 64 MB
  (faixas usadas nos ultimos 3 frames nao sao sobrescritas -> bypass). 823d38e8: cache de 192 MB.
- Rampa (Kratos vai e volta, f4753): ~11 fps no trecho, passo do motor 3-4 quadros por frame.
  Teste proposto: sdmc:/switch/gow3/motor_passo_max = 2.

## Log 158 (823d38e8) e build 678713b0

- Anel de upload resolvido (2 frames cheios; cache de vertices chegou a 152 MB). Agua continua ausente:
  nao era o anel (sem captura da agua).
- Desempenho no trecho lento: GPU 62 ms/frame, passada principal 45 ms (575 draws, 720x408), CPU
  submit 31-37 ms com espera do frame anterior 24-52 ms: limitado pela GPU. Tempos por draw sem
  dk_gpu_prof nao valem (draws de 0 amostras com 750 us absorvem o trabalho anterior).
- 678713b0: pixel shaders sem "precise" (o VS mantem, por causa da pre-passada + EQUAL); TCacheVersion 5
  (retraducao completa). dk_ps_precise volta ao antigo.
- Experimentos sugeridos: dk_ps_trivial (limite por pixel shader?), dk_scale menor, dk_gpu_prof.

## Log 159 (sem pasta enviada; lido do SD pelo DBI) — build 678713b0 → 213a54ef

- Captura (L+R+ZL+ZR) em Hades derrubou o console: erpt 2162-0004 sem ProgramId, sem crash report do
  Atmosphere, sem crash.txt, e nenhuma linha de trace no log (cada linha tem fflush) — morreu no
  primeiro draw rastreado. Suspeita: DumpCapturedTexture passava ao fwrite o ponteiro da memoria do
  guest (ate 1 MB alem do que a decodificacao tocou); paginas sob demanda nunca mapeadas chegam ao FS
  por IPC. 213a54ef copia para um buffer do host (com GuestReadable) e loga cada textura antes de gravar.
- Desempenho com pixel shaders sem `precise` (678713b0), Hades: GPU 45.7 ms/frame (log 158: ~62),
  passada principal 30.1 ms (era 45). fps ainda 14-15: present espera 43 ms pelo frame anterior.

## Log 160 (lido do SD) — build 213a54ef → cb801cec

- A captura derrubou o console de novo antes do primeiro "captura: textura". Os novos
  atmosphere/fatal_errors sao do ams.mitm (program 0x010041544D530000), x0 = 0xEC01 (svc
  ResultCancelled): o mitm do FS aborta numa escrita do jogo. cb801cec grava todo arquivo da
  captura (texturas, bytes brutos, alvos) por um buffer de 128 KB no .bss sem buffer do FILE
  (WriteCaptureFile) e loga antes da decodificacao e depois de cada gravacao.

## Log 161 (lido do SD) — captura funcionou (cb801cec); build cbacd609

- Captura em Hades ok: 91 alvos, 1808 draws. A agua do Estige e o programa 258 (12 draws, alvo
  0x21905f0000, blend 4/0/5, le a copia de profundidade 0x219caa0000 e a cena 0x2190df0000 como
  refracao). E o UNICO programa do frame com atributos sem memoria legivel: os de stride 28
  (a0 = posicao 32x3, a2, a3, a5, a6) nao ganham buffer, so o stream de stride 12 (vb0). Posicao
  zero = agua invisivel.
- cbacd609 loga "[deko3d] V# ilegivel" (24 vezes por sessao, sem precisar de captura): base,
  palavras do V#, svcQueryMemory do endereco e o VS.
- Tambem visto: textura 2048x2048 0x21ab2ef200 (programas 231/232) com o cache DIFERENTE da memoria
  desde o frame 2358 (nao recarregada).

## Log 162 (lido do SD) — causa da agua; build 89dac310

- "V# ilegivel": programa 259 (agua), base 0x6fd9b7c000 (+0x18000 por draw), numa faixa nao
  mapeada; nenhuma outra referencia no log.
- FUN_000dbaa0 (eboot) monta o draw: cada stream (param_5 +0/+0xc/+0x14 = a0/a2/a3 de stride 28) e
  gravado como u32: dentro da video arena (DAT_014b92e8 base, DAT_003cd918 tamanho) = offset|2;
  fora = offset de 32 bits relativo ao proprio slot. No PS4 tudo fica a poucos GB; aqui heap de
  memoria direta (0x3e..), regiao de stack (0x6f..) e pool da GPU (0x6b..) ficam centenas de GB
  separados e o offset da a volta: o V# chega com os 32 bits baixos certos e o alto errado.
  Os dados devem estar em 0x3ed9b7c000 (heap).
- 89dac310: RebaseFarPointer (gow3_render_dk.cpp) — V# ilegivel: procura base + k*4 GB fora da
  arena, primeiro na memoria sob demanda do jogo, depois em qualquer mapeada; memoriza por janela
  de 4 GB e loga "[deko3d] ponteiro distante". main.c exporta gow3_video_arena().
- Correcao de verdade (futura): deixar todas as regioes do guest a menos de 2 GB umas das outras;
  outros sistemas podem usar o mesmo esquema relativo (so a GPU leu este, por isso nao caiu).

## Log 163 — agua visivel (89dac310); templo de Hades lento

- RebaseFarPointer: programa 258, 0x4c61f28000 -> 0x2061f28000 (-44 x 4 GB, memoria mapeada fora
  dos pools sob demanda). Usuario confirma a agua.
- Vista do templo: GPU 117 ms/frame, passada principal 101 ms em 1047 draws (720x408); custo da
  passada linear no numero de draws (~95 us/draw: 196->20 ms, 531->45, 899->79, 1047->101), 2 M
  vertices/frame. Pre-passada (13/14, w1 f3) e principal (EQUAL w0, variante early-Z) em blocos
  separados; texturas limitadas a 256 px com mips. Tempos por programa sem dk_gpu_prof nao sao
  confiaveis. Pedido: teste com dk_gpu_prof e outro com dk_ps_trivial na vista do templo.

## Log 164 (dk_ps_trivial curto, sem templo; dk_gpu_prof deu erro em dkCmdBufBarrier e sumiu a agua) — build 83f5f012

- O log 163 ja respondia: "draws mais lentos do frame capturado" mostra draws com 0 amostras a
  300-850 us (prog 393: 2187 vertices, 0 amostras, 847 us) -> custo de vertices, nao de pixels.
- VS da cena (dk_p261_vs.glsl): lacos de luzes pontuais por vertice, contagem lida do UBO
  (buf86 palavra 36/40), guardados por gow3_loops > 4096.
- Bug: Upload() copiava so `bytes`, mas o UBO e ligado com o tamanho arredondado a 256; a cauda
  tinha dados de frames anteriores (no GCN, ler alem do V# da 0). Uma contagem logo depois do fim
  do buffer vira lixo -> laco ate 4096 por vertice. 83f5f012 zera a cauda e reserva o tamanho
  arredondado no anel. Sem mudanca nos shaders (cache continua valido).

## Log 165 (83f5f012, reino de Hades) — cauda zerada sem efeito; build 5452a539

- Passada principal igual (~90 us/draw: 471 draws 24 ms, 1162 draws 103 ms). A hipotese da cauda
  do UBO (laco ate 4096) nao era o custo (a correcao fica: e a semantica certa do GCN).
- Mesmo VS simples da pre-passada (prog 13/14) tem draws de 300-1200 vertices e 0 amostras a
  ~575 us no frame medido draw a draw (carimbos serializam; numeros por draw so relativos).
- PC (uam do container gow3-uam-build + out/envytools/envydis): VS de cena p261 = 1408 instrucoes,
  160 LDC indexadas (`ld b32 c6[R+N]`) e 235 icmp: cada leitura dinamica de constante via
  gow3u_pick = 4 LDC + selects (~7 instrucoes); o caminho TGSI do UAM so enderessa UBO por vec4.
  Indices literais (41 de 129) ja viravam operando constante; dobra-los no texto tira so os icmp
  (1408 -> 1216, -13%). Ficou atras de `dk_ubo_literal` (recompila tudo; padrao mantem o cache).
- 5452a539: o relatorio "GPU por programa" grava o GLSL dos 8 programas mais caros
  (sdmc:/switch/gow3/glsl/top_p<n>_vs/ps.glsl) para analise no PC.
- Proximo: leitura dinamica de constante com 1 acesso (LDC por byte no UAM, ou SSBO/LDG so para os
  buffers indexados por atributo de vertice, ex. matrizes de ossos).

## Log 166 (5452a539) — GLSL vazio (programas vindos do tcache); build 625db0e0

- Os programas do cache de traducao nao guardam GLSL: o dump saiu "0 + 0 bytes". 625db0e0 guarda
  o hash do modulo DKSH de cada estagio (DkProgram::module) e o log "programa caro N: modulos VS
  <h> PS <h>" -> baixar sdmc:/switch/gow3/dksh/<h>.dksh (30936 modulos no SD).
- Amostra de 77 modulos do SD (.logs/166_/dksh), desmontados (codigo em [control_sz, +code_sz)):
  VS de cena 900-2300 instrucoes. Caminho UBO: ~360 LDC b32 + ~260 icmp + ~250 lop por vertice
  (gow3u_pick). Caminho SSBO (buffer > 64 KB): ~116 `ld e b32` globais, cada um com imnmx (limite)
  + iadd cc/x (endereco de 64 bits) + shl. No GCN essas leituras sao s_buffer_load (unidade escalar,
  uma vez por wave); aqui cada vertice repete cada leitura com 4-7 instrucoes.
- Caminhos de correcao: (1) UAM/TGSI: UBO indireto por byte (1 LDC em vez de 4 + selects);
  (2) agrupar s_buffer_load_dwordxN em leituras vec4 quando o offset e alinhado;
  (3) ler os s_buffer_load uniformes uma vez (ja sao uniformes: o LDC com indice uniforme e broadcast).

## Log 167 (625db0e0) — modulos dos programas caros; clocks; build 1bec3cad

- Programas mais caros em Hades (277: 14 ms/120 draws, 272: 10 ms/89, 286: 7,5 ms/48): VS 1481
  instrucoes com 160 LDC indexadas e 18 desvios; PS 314-386 instrucoes, 4 texturas. O custo e o VS.
- pt-nx (github.com/r4lix/pt-nx, clonado em third_party/_ext/pt-nx): GPU portatil 307 MHz -> 1152
  MHz levou a cena de ~60 ms para ~27 ms; memoria 1331 -> 1600 MHz +8%. Clock manager (hoc:clk /
  sysclk:ipc) repoe os clocks a cada tick: usam o override (comando 8, {modulo, hz}).
- Nosso nx_apply_clock_boost (GPU 460 MHz) rodava sem clkrstInitialize e sem o override: sem efeito
  provavel. 1bec3cad: clocks_nx.c (escrito do zero) — clkrstInitialize, sessoes CPU/GPU/EMC, taxa
  permitida mais alta <= gpu_mhz (padrao 768) / cpu_mhz (1785) / mem_mhz (1600), override do
  gerenciador se houver (liberado no exit), senao clkrst reaplicado a cada 3 s pelo watchdog;
  log [CLOCK] com taxas permitidas e atuais. clock_off desliga.
- SpartanPort (fetch ate ab506a7f): launcher, taxa de motor livre (PC), patches de resolucao
  maiores; nada direto para o gargalo. Patches de resolucao usam "single-sample scene buffers"
  (0x55a876 = 90 90) — a avaliar.
- LSFG (frame generation do pt-nx): Vulkan/nxvk com shaders do Lossless.dll do usuario; nosso
  renderer e deko3d — inviavel por ora e ruim com base de 6-15 fps.

## Log 168 (1bec3cad) — tela preta na lista de saves; build 098450cf

- Nenhuma linha [CLOCK]/[WATCHDOG]; LoadHDD parada em svcSendSyncRequest. smGetService("hoc:clk")
  num servico nao registrado espera o registro: o watchdog bloqueou e a IPC da lista de saves ao sm
  esperou atras dele. A libnx daqui nao tem smAtmosphereHasService.
- 098450cf: gerenciador de clock so se nomeado em sdmc:/switch/gow3/clock_manager ("sysclk"/"hoc");
  sem o arquivo, clkrst direto (reaplicado a cada 3 s).

## Log 169 (098450cf, clock_manager=sysclk) — tela preta de novo; build 70d426d4

- O nome do servico do sys-clk e "sys:clk" (retronx-team/sys-clk common/include/sysclk/ipc.h;
  SetOverride = 8, args {SysClkModule module; u32 hz}); "sysclk:ipc" (copiado do pt-nx) nao existe e o
  smGetService bloqueou de novo. Usuario: Ultrahand 2.5.3 + sys-clk 2.0.1+r28.
- 70d426d4: busca de "sys:clk" e "hoc:clk" em duas threads, cada uma com sessao propria ao sm
  (svcConnectToNamedPort("sm:") + tipc RegisterClient/GetServiceHandle); espera ate 1 s; quem
  bloquear fica so na propria sessao. Arquivo clock_manager nao e mais usado.

## Log 170 (70d426d4, sys-clk 2.0.1+r28 com GPU 921 -> limitada a 768) — clocks; build 73053f4e

- [CLOCK]: nenhum gerenciador respondeu em 1 s pela sessao propria; clkrst direto: CPU 1785, GPU 768,
  memoria 1600 (taxas GPU permitidas ate 921). Passada principal igual a 165/167 (~90-100 us/draw):
  o sys-clk ja mantinha a GPU em 768 -> sem ganho.
- Material do usuario (clonado em third_party/_ext):
  - renut-nx docs/deko3d-shader-optimisations.md e deko3d-renderer.md: mesmo uam; VS com skinning
    "memory-bound", 89 us por draw com poucos pixels (o nosso numero); passes no uam (offset fold de
    loads globais, 128-bit loads alinhados, PRMT, DomCSE...), skin once (fur shells).
  - renut_nx_ultimate_base app/thirdparty/uam PATCHES.md: correcoes de escalonamento do uam
    (6: sched inicial 0x7e0 em vez de memoria nao inicializada; 7: sem dual issue; 8: stall 2 antes
    de bloco novo). Repo GPL-3.0 (uam: zlib/MIT).
  - mkdd-nx OPTIMIZATION.md: "se o numero nao muda quando a carga muda, nao mede a carga"; GPU TEST
    alternando uma mudanca por vez na mesma cena.
  - nfsmw-nx switch_sysclk.cpp: sm comando 65100 (AtmosphereHasService, TIPC em 12.0+) antes de
    smGetService; nomes sys:clk, hoc:clk, hocclk, sysclk, clk:sys, sys:oc. Tambem FPS no Status Monitor
    via SaltyNX (console-overlays.md).
  - masagrator/sys-botbase (fork 2.6-files-kill): controle remoto por TCP 6000 (botoes, pixelPeek,
    fileRead/Write, killGame), sem autenticacao. Compilado em out/sysbot_release (430000000000000B);
    cliente tools/swbot.py.
- Analise do GLSL (VS de 164_): de 4284 leituras de constante, 1851 com indice constante (o uam ja
  dobra), 1524 literais, 525 indexadas por outra constante (uniformes), 384 de lacos (uniformes).
  A conta de instrucoes nao explica 90 us/draw.
- 73053f4e: (1) A/B da GPU no jogo: L3+R3 alterna modo 0 normal / 1 PS branco / 2 VS nulo (fora da
  tela) + PS branco / 3 sem draws; linhas "[A/B] modo M: GPU X ms/frame, D draws/frame, Y us/draw"
  a cada 30 frames medidos. (2) clocks: AtmosphereHasService para cada nome antes do smGetService.

## Log 171 (73053f4e) — A/B da GPU no reino de Hades; build 27352bcb

- sys-clk encontrado por AtmosphereHasService ("sys:clk"); override 768/1785/1600.
- A/B (L3+R3), ~2500 draws/frame (pre-passada + principal):
  modo 0 normal 120-134 ms/frame; modo 1 PS branco 64-68 ms; modo 2 VS nulo + PS branco 4.3-5.4 ms;
  modo 3 sem draws 3.4-3.6 ms. => custo fixo por draw ~0.4 us (nao e o problema); VS + raster ~60 ms;
  PS ~60 ms.
- VS: as leituras dinamicas de constante (gow3u_pick: 4 LDC + selects) tem indice base*16+k ou
  (luz*48+k)>>2: componente conhecido. gow3_ubo_residue.h: residuo modulo 2^k de cada variavel
  (+ - * << >> & e casts, todas as atribuicoes ate ponto fixo); leitura direta do componente, com
  "B + k" (B multiplo de 4) como data[(B>>2) + k/4] para as leituras de uma linha compartilharem o
  endereco. tools/ubo_residue.py (prototipo independente) e o C++ escolhem o mesmo componente nas
  4284 leituras dos 37 VS de 164_; todos compilam no uam do PC; VS 52334 -> 26612 instrucoes (-49%),
  LDC indexadas /4, icmp 0, GPRs -6 nos de cena. Verificado no envydis: .y/.z/.w leem +4/+8/+0xc.
- Padrao novo (cache de traducao refeito: formato 6); sdmc:/switch/gow3/dk_ubo_pick volta ao antigo
  (cache antigo valido). Log: "[deko3d] leituras de constantes traduzidas (total): N diretas, M por
  gow3u_pick".

## Log 172 (27352bcb, leituras diretas de constantes) — primeira sessao (cache refeito)

- "leituras de constantes traduzidas": 6526 diretas, 0 por gow3u_pick (todas com componente conhecido).
- Cenas com mais de 1500 draws/frame: 51.4 -> 37.4 us/draw (A/B modo 0, log 171 -> 172), GPU media
  114 -> 77 ms. Passada principal: ~83-93 -> ~58-73 us/draw. FPS em Hades ainda 10-16 (sessao com
  recompilacao). Proximo: PS (~metade do custo no A/B do log 171).

## Sessao 173 (27352bcb) — primeiro teste remoto com sys-botbase (<IP do console>)

- sys-botbase: listagem, fileSize/fileRead de arquivos fechados, pixelPeek, combo de botoes ok.
  Arquivos que o jogo mantem abertos (gow3.log, status.txt, fps.csv) dao -1 (bloqueados).
- A/B pelo overlay das capturas: modo 0 (cena) 7.7 fps / 129 ms; nos modos de teste (tela branca)
  12-14 fps / 71-86 ms: sem o trabalho de GPU a CPU (jogo + gravacao de ~2500 draws, submit ~70 ms no
  log 171) segura ~13 fps. Alguns apertos L3+R3 podem nao ter sido lidos (o jogo le o pad poucas vezes
  por segundo); sem o log nao da para saber o modo de cada captura.
- ef85ca01: live.txt a cada 6 s (aberto/escrito/fechado pelo watchdog): status + ultimas 96 linhas de
  [A/B], [FPS], GPU por passada/programa, GPU TEMPO, compilacao, falhas (anel em memoria em gpu_gl.c).
- Log da sessao 173 lido pelo sys-botbase depois de fechar o jogo (.logs/173_). A/B limpo, mesma
  vista de Hades, ~2150 draws/frame: modo 0 ~83 ms GPU (log 171: ~125); modo 1 ~38 (65); modo 2 ~4;
  modo 3 ~3.3. VS+raster ~60 -> ~34 ms; PS ~60 -> ~45 ms (os PS tambem liam constantes por pick).
  CPU (submit) ~59-62 ms em todos os modos: alvos 1.2, programa 13.9, estado 1.5, buffers 15.2,
  texturas 8.0, vertices 17.0 ms por frame (~28 us de CPU por draw).
- ef85ca01 instalado pelo sys-botbase (put + leitura de volta: md5 igual, 13 s).

## Sessao 174 (ef85ca01, live.txt) — CPU x GPU
- live.txt lido ao vivo. Modo 0: 7.7 fps, 130 ms = submit 59 + espera do frame anterior 73 + jogo 0;
  modo 1: 11.8 fps, 85 ms = submit 65 + present 6 + jogo 13 (CPU). GPU medida 85 / 40 ms.
- O frame inteiro e uma lista enviada no fim (EndFrame); o carimbo final e escrito quando o
  processador de comandos chega nele, nao quando os draws terminam: a GPU real no modo 0 deve ser
  ~130 ms (a thread espera 70 ms pela fence depois de gravar 60).
- Dos apertos L3+R3 remotos, metade nao foi lida (o jogo le o pad ~18 vezes/s).
- e60f196b: barreira completa antes do carimbo do fim do frame (padrao; GPU medida = real);
  live_cmd.txt (escrito pelo sys-botbase, lido/apagado pelo watchdog a cada 3 s): "ab <0-3>",
  "endbarrier <0|1>". Instalado pelo sys-botbase.

## Sessao 175 (e60f196b) — fundo escuro/pontilhado e agua sumida; build 167b7ec9
- Com a barreira de fim de frame: GPU medida ~82 ms (igual): a hipotese do carimbo adiantado nao se
  confirmou; a thread ainda espera ~65 ms pela fence depois de gravar ~55 (a investigar).
- "endbarrier 0" por live_cmd.txt aplicado (log [CMD]): o fundo continuou escuro -> nao e a barreira.
- Suspeita: RebaseFarPointer testava primeiro as reservas sob demanda (gigabytes que leem zero ate
  serem tocados); com outro layout de ASLR um candidato nelas vence -> agua com vertices zero.
- 167b7ec9: candidato so onde ha dados do jogo: gow3_guest_data_at (lazy_mem.c) = chunk sob demanda
  ja mapeado, ou memoria MemType_Heap; heap primeiro; o log lista todos os candidatos com dados.
  live.txt passa a incluir "ponteiro distante" e "V# ilegivel".

## Sessao 176 (167b7ec9) — fundo limpo de novo; calibracao do relogio da GPU (build 0df7aaea)
- "ponteiro distante: programa 256, V# 0x20c02ac000 lido em 0x51c02ac000 (49 x 4 GB, heap); candidatos
  com dados: 49(heap)": um unico candidato com dados; a cena voltou ao normal (fundo sem escurecer).
- Conta que fecha os tres modos: GPU real ~= 1.6 x a medida (625/384 de novo?). Modo 0: 82 x 1.6 =
  131 ms = gravacao 60 + espera 70; modo 1: 40 x 1.6 = 64 < 65 de gravacao -> espera ~0 (6 ms).
- 0df7aaea: "[A/B] relogio": inicios de 30 frames (st[1]) em tempo de GPU convertido x envios no tempo
  de CPU; razao 1.0 = conversao certa (quando a GPU limita).

## Sessao 177 (0df7aaea) — relogio certo; GPU parada ~45 ms por frame (build 00258630)
- "[A/B] relogio ... CPU/GPU 1.00" (dezenas de janelas, Hades e fora): GpuNs converte certo; a
  hipotese de 1.6x caiu.
- Hades: inicios de frame na GPU a ~133 ms (= periodo), GPU ocupada 85-90 ms (st[1]->st[3]): ~45 ms
  por frame com a GPU sem trabalho. Fora de Hades: 11-19 fps, GPU 30-60 ms.
- deko3d (fonte lida): dkQueueSubmitCommands nao envia; so dkQueueFlush/dkQueuePresentImage fazem o
  kickoff (signalFence(true) so poe flush de cache); dkQueueAcquireImage/WaitFence nao enviam;
  dkFenceWait nao envia. Logo o frame so vai para a GPU no present, depois da espera pela cerca do
  anterior.
- 00258630: "[A/B] linha do tempo": em ms desde o kickoff do frame anterior, inicio/fim da GPU dele
  (carimbos / 32 na escala do contador do sistema), fim da gravacao deste, espera da cerca. Teste
  "flush N" por live_cmd.txt: envio parcial (FinishList + Submit + Flush) a cada N draws e no fim da
  lista principal, para a GPU comecar o frame enquanto a CPU grava. Removido o log do relogio.

## Log 177 (0df7aaea) — agua sumiu de novo, sem "ponteiro distante"; build 555e2174 instalada
- Nenhuma linha "ponteiro distante"/"V# ilegivel": o endereco embrulhado caiu em memoria LEGIVEL.
  Layout: regiao de stack 0x79b5200000 (heap do motor 1090 MB sob demanda em 0x79dd7..., 128 MB de
  memoria direta tipo 0 em 0x7a218...), blocos de MapDirect < 64 MB no heap em 0x6f0a..0x6f39
  (50 blocos), arena 1938 MB em 0x73f48... O slot do offset (pacote do draw, FUN_000dbaa0: lVar7 =
  param_1[6 + param_1[0xc]], buffer duplo) fica na regiao de stack; o stream num bloco do heap:
  W = slot + sext(T - slot) cai a +-2 GB do slot, dentro da reserva sob demanda (zero) -> agua vazia.
- 555e2174: ResolveStream substitui RebaseFarPointer. Teste pelos mapeamentos do proprio jogo
  (x64ctx.c gow3_direct_map_at: 1 = bloco de MapDirect do heap, 2 = MapDirect grande sob demanda
  com o chunk escrito; memoria flexivel excluida): V# fora da arena e fora de mapeamento procura
  k x 4 GB num mapeamento (bloco primeiro); sem nenhum, o criterio antigo (heap). Respostas por
  endereco ate o jogo mapear/liberar (geracao). Log mostra se o V# era ilegivel, vazio ou com dados.
- Tambem: live.txt com "linhas raras" fixas no topo (ponteiro distante, V# ilegivel, erros); janela
  sem candidato procurada de novo a cada 256 usos; linha do tempo + "flush N" (sessao 177 acima).

## Sessao 178 (555e2174) — agua visivel; envio parcial dobra o ritmo da GPU em Hades (build ee0e37b1)
- Agua aparece no rio (captura). Programa 43/44: V#s legiveis com dados fora dos mapeamentos, sem
  candidatos, mantidos (32 linhas gastas com eles; o log agora so mostra movidos/problemas).
- Linha do tempo: carimbos da GPU / 32 caem na base do contador do sistema (inicio -1 ms do
  kickoff). Rio (CPU limita): GPU de -1 a 31 ms, gravacao ate 40-50, espera ~0.
- Hades, mesma vista, por live_cmd.txt:
  - flush 0: 6.9 fps (144 ms); GPU de -1 a ~88 (carimbos), gravacao ate ~70, espera da cerca de
    ~70 a ~141: a cerca chega ~55 ms depois do ultimo carimbo.
  - flush 200: 10.7 fps (93 ms); GPU do frame comeca ~55 ms antes do kickoff, cerca em ~94.
  - flush 50: 10.3 fps (97 ms); igual. Sem artefatos.
  - Com envio parcial a GPU limita a ~94 ms/frame; a gravacao (~70-85 ms) vem logo atras.
- ee0e37b1: envio parcial padrao a cada 200 draws (dk_no_flush desliga); live.txt com linhas de
  ate 1100 bytes (o [GPU TEMPO] inteiro), gravado em pedacos de 16 KB.
- Log 178 (lido apos fechar): passada principal de Hades 48 ms em 640 draws (720x408 fmt 47 +
  profundidade, EQUAL sobre a pre-passada 720x432 fmt 43 de ~3 ms); programa 50 (PS 226 regs) ~3-6 ms.
- Ideia do usuario: renderizar o fundo distante com menos qualidade. Maxwell nao tem VRS; antes de
  construir, medir: 783bde1d (instalada) traz "farcut T" por live_cmd.txt: teste de limites de
  profundidade (dkCmdBufSetDepthBounds) nos draws EQUAL da passada principal: so pixels com
  profundidade gravada em [0, T] (T < 0: [-T, 1]) sao sombreados; o fundo fica sem cor. O ganho de
  fps = custo de pixel do cenario distante (o VS continua igual).
- Sessao 179 (783bde1d): "farcut" nao teve efeito nenhum: 0.99/0.5/-0.5/0.9999/0.999/0.75/-0.75/
  -0.99/-0.9999 e ate 0.00001 (todo pixel fora) deram a mesma imagem e ~9.5-10 fps -> o teste de
  limites de profundidade nao age aqui (dkCmdBufSetDepthBounds sem efeito; nao investigado).
  Agua: "programa 258, V# 0x46d40a5000 (legivel, vazio) lido em 0x73d40a5000 (45 x 4 GB, heap (sem
  mapeamento))": o stream da agua vem do malloc do jogo, nao de MapDirect; o caminho de reserva
  (heap) resolveu. As respostas sao refeitas a cada mudanca de mapeamento (linhas repetidas).
- 45733021 (nao instalada): "topcut F": scissor na passada principal (draws EQUAL) cortando a fracao
  F de cima do alvo (onde fica o fundo na vista de Hades); mede o custo de pixel do fundo.
- Sessao 180 (45733021), Hades: "topcut 0.5" e "0.65" nos draws EQUAL: imagem igual (o alvo guarda o
  conteudo dos frames anteriores; camera parada) e GPU igual: passada principal 76.9 -> 76.1 -> 76.2
  ms/frame (1200 draws), 10.0-10.1 fps. Cortar 50-65% dos pixels EQUAL nao ganha nada: ou o custo
  esta nos draws que nao sao EQUAL (fundo desenhado sem pre-passada?) ou nos vertices.
- dde9cdc8 (nao instalada): "topcut F M" (M 0 = EQUAL, 1 = todos os draws em alvos de altura >= 400,
  2 = esses menos os EQUAL); "[deko3d] GPU por tipo de draw no frame capturado": tempo, draws,
  vertices e amostras por estado de profundidade (EQUAL / escreve / testa sem escrever / sem).

## Sessao 181 (dde9cdc8) — Hades: o custo e por draw (CPU e GPU), nao por pixel do fundo
- topcut 0.5 modo 1 (todos os draws dos alvos grandes, metade de cima cortada): GPU 87-92 vs 92-99
  ms (~5%); modo 2 (so os nao-EQUAL): nada. Pixels do fundo custam pouco.
- "GPU por tipo de draw" (frame capturado, inflado pelos contadores por draw): EQUAL 79 ms em 1253
  draws (1.4 M vertices, 587 mil amostras ~ 470 px/draw); pre-passada (escreve profundidade) 19 ms nos
  mesmos 1289 draws/1.44 M vertices; sem profundidade 20 ms em 56 draws (pos-processamento, 7 M
  amostras); testa sem escrever 2 ms.
- A/B com envio parcial: modos 1/2/3 (PS branco / VS nulo / sem draws) -> a GPU termina logo apos o
  kickoff e o periodo fica ~89-90 ms: a CPU limita quase igual a GPU (modo 0 ~95 ms).
- [GPU TEMPO] Hades (2400 draws, 2.6 M vertices): submit 67-69 ms (programa 14.9, buffers 16.0,
  vertices 21, texturas 9, estado 1.8, alvos 1.4, chamada 1.0), espera do jogo 3-17, espera da cerca
  0-24; ~28 us de CPU por draw. Sem trabalho de GPU (modo 3): 69 + 3.6 + 16 = ~89 ms.
- Conclusao: o fundo pesa pelo NUMERO de objetos (2400 draws vs ~900 fora de Hades), na gravacao
  (CPU) e por draw na GPU. Proximos: (1) cortar o custo de CPU por draw (programa/buffers/vertices);
  (2) medir quantos draws EQUAL dao 0 amostras (invisiveis atras da pre-passada) e pular os que
  ficaram invisiveis no frame anterior (ideia do usuario, versao "nao desenhar o que nao aparece").
- Log 180: o anel de upload copia ~45 MB por frame em Hades (vertices ~20.8 MB, indices ~10.2 MB,
  buffers ~11 MB) para memoria nao cacheada pela CPU; o cache de vertices marca uma faixa como
  dinamica na primeira mudanca da soma amostrada e nunca mais a recoloca no cache.
- eedbf4f8 (nao instalada): faixa dinamica cuja soma fica igual por 8 frames volta ao cache (copia
  nova; dk_no_vcache_recover desliga); [GPU TEMPO] ganha "subfases" (ShaderCode, ProgramSpec,
  BindStageBuffers, Upload, BindTextures, BindVertexInputs, CachedRangeFor, ResolveStream, Settled),
  MB enviados por frame e os motivos do ring (dinamicos/pequenos/sem espaco, recuperados); "GPU por
  tipo de draw" conta os draws sem nenhuma amostra (invisiveis) e o tempo deles.

## Sessao 182 (eedbf4f8) — Hades: 38% dos draws da passada principal nao desenham nada
- [GPU TEMPO] (2390 draws): upload 16.2 MB/frame (os ~45 MB eram picos/frames capturados); ring:
  dinamicos 0.1 MB, pequenos (<4 KB) 5.1 MB, sem espaco no cache 9.9 MB; 0 recuperados (a hipotese
  "dinamico para sempre" nao se confirmou). Subfases (ms/frame): ProgramSpec 12.6, BindStageBuffers
  14.4, BindVertexInputs 14.3 (CachedRangeFor 6.3), BindTextures 6.3, Upload 5.1, ShaderCode 1.0.
- Frame capturado: EQUAL 2472 draws, 946 sem nenhuma amostra (46 de 149.5 ms); pre-passada 898 de
  2504 sem amostra (5.6 de 27.8 ms). Pular os invisiveis economizaria ~30% da passada principal e o
  custo de CPU deles, mas deko3d nao expoe renderizacao condicional e as consultas por draw
  serializam a GPU (frame capturado ~2x mais lento).
- c0289729: cache de vertices 192 -> 320 MB e faixas a partir de 1 KB (antes 4 KB); RefreshFlatBuf de
  BindStageBuffers pulado quando ProgramSpec ja o fez no mesmo draw; subfases UboMask e RefreshFlatBuf.
- c089b920 (instalada; inclui c0289729): oclusao pela pre-passada. third_party/deko3d (v0.5.0, zlib)
  so pelos headers internos: switch/gpulib/shim/gow3_dk_ext.cpp escreve SET_RENDER_ENABLE_A/B/C
  (metodos 0x554-0x556 do 3D, modo RENDER_IF_NOT_EQUAL compara os relatorios em addr e addr+16).
  Draw da pre-passada (escreve profundidade) medido por relatorios SamplesPassed antes/depois; o draw
  EQUAL do mesmo objeto (indice guest, contagem, offsets) fica condicionado. live_cmd "occl 0|1|2"
  (1 = so relatorios, para medir o custo). Relatorio a cada 300 frames: medidos, condicionados,
  pulados. Obs.: o link usa -ldeko3dd (debug); dekotools (GPL, para recompilar o deko3d) nao foi
  compilado (permissao negada); a extensao nao precisa dele.

## Sessao 184 (c089b920) — oclusao pela pre-passada funciona: Hades 10.3 -> 11.8 fps
- Mesma vista, 30 s cada: occl 0: cerca em ~90-100 ms, 10.3 fps; occl 1 (so relatorios, 691 draws
  medidos/frame): 10.3 fps (custo ~0); occl 2: 767 medidos, 635 condicionados, 324 pulados pela GPU
  por frame, cerca em ~82-85 ms, 11.8 fps. Capturas iguais (camera parada; falta testar andando).
- CPU (c0289729 dentro): gravacao termina em ~56-73 ms (antes ~73-88). Subfases: ProgramSpec 14.2
  (agora com o RefreshFlatBuf), BindStageBuffers 7.1 (era 14.4), BindVertexInputs 12.4,
  CachedRangeFor 9.3 (era 6.3: mais faixas no cache), BindTextures 6.6, Upload 2.2 (era 5.1); upload
  5.4 MB/frame (era 16.2), sem espaco 0. A GPU volta a ser o limite.
- Sessao 185 (c089b920, occl 2 ligado, usuario andando): nada sumindo. Area seguinte: 15-20 fps
  (~250-300 draws na passada principal, ~120 pulados por frame). Travadas de 1-2 fps com quadros de
  4-22 s ao entrar na area nova: [GPU TEMPO] "Settled 61.1 ms" por frame (300 frames ~ 18 s) = os
  programas que saem da fila finalizados na thread de GPU com linha de log + registro do tcache
  gravados e fflush no SD enquanto o jogo le a area do SD.
- d6b1a3dc (nao instalada): gravacoes no SD da thread de GPU (render_log, registros do tcache) por
  uma thread propria (gpu_gl.c gpu_sd_write, anel de 1 MB; cheio = grava na hora); occl 2 padrao
  (dk_no_occl desliga).
- Usuario: o fundo parece ter textura mais bonita que o que esta perto -> texturas carregadas com
  lado maximo 256 (tex_max_dim, padrao 256; tex_budget_mb). Perto, 256 px fica borrado.
- d6b1a3dc instalada. Perfil da CPU do jogo em Hades ([PERFIL]): nucleos dos laços guest ~90%
  ocupados (main 26%, brbDriver 16-22%, Workers ~35%); thread de GPU no nucleo 1 (0x2B), traducao
  (0x2A) e UAM (0x2B) no nucleo 2; o nucleo 3 nao e do processo.
- 4d8afcf4 (nao instalada): ProgramSpec guardado por (infos dos estagios, bases, palavras do
  user data achatado) — o walker SRT (interpretador x86, xbyak_interp.cpp) continua rodando, mas
  Specialization/UboMask so na primeira vez (live_cmd "specmemo 0" desliga); subfase RefreshFlatBuf
  agora mede o walker dos dois estagios; faixa de vertices/indices ja validada no mesmo frame nao
  recalcula a soma amostrada; gow3_guest_readable guarda as regioes sob demanda no cache de 8.

## Sessao 187 (4d8afcf4) — benchmark na vista de Hades (40 s por estado)
- specmemo 1 / 0 / 1: FPS 11.3 / 11.4 / 12.0 (GPU limita, ~82-90 ms); gravacao termina em ~50-60 ms
  (antes 56-73). ProgramSpec 12.2 / 12.1 / 11.9 ms, dos quais o walker SRT (RefreshFlatBuf) 9.0-9.2:
  o cache de variante acerta ~62% (1552 de 2513; as palavras mudam por frame, ex. constantes em anel)
  e economiza ~0.1-0.3 ms -> sem efeito; o walker e o custo. CachedRangeFor 5.8 (era 9.3) com ~3250
  faixas por frame ja vistas no frame; BindVertexInputs 9.2 (era 12.4). Pior quadro 183-226 ms.
- GPU por passada: passada principal 63.2 de 85 ms (1202 draws, ~52 us/draw); pre-passada 6.8 ms;
  oclusao: ~700 condicionados, ~311 pulados por frame.
- Proximo: GPU limita por ~30 ms. Build com "abscope N" (0 todos, 1 so EQUAL, 2 so os outros) para
  os modos A/B: separar VS e PS da passada principal.
- Usuario (log 188): saia do Kratos e da Atena "pulando" (render bugado). Suspeitas, por ordem: a
  recuperacao de faixas dinamicas (eedbf4f8: volta ao cache apos 8 frames com a soma AMOSTRADA
  igual; tecido simulado muda em partes nao amostradas), faixas a partir de 1 KB (c0289729), o pulo
  de faixas ja vistas no frame (4d8afcf4), a oclusao (c089b920).
- 4f8b0844 (instalada; inclui 5a2cb494 "abscope"): recuperacao DESLIGADA por padrao (0-5 por frame,
  sem ganho); live_cmd "vcache 0|1", "vskip 0|1", "vrecover 0|1", "vmin N" para isolar.
- Menu/inicio (log 187): 47 fps com 3 draws; submit 16 ms dos quais ~13.5 ms esperando o jogo
  (WAIT_REG_MEM) enquanto carrega WADs: ali limita o jogo, nao o render.

## Sessao 188 (4f8b0844) — rosto do Kratos no menu some em blocos
- Menu inicial: 40 fps; GPU ~10.5 ms, submit 8.5 ms, esperando o jogo 14.7 ms por frame -> limita a
  CPU do jogo (~25 ms por frame), nao o render.
- Rosto do Kratos "tremendo/sumindo": nao muda com vcache 0, nem occl 0, nem dk_no_zcull. Rajada de 16
  capturas: numa delas o rosto aparece com blocos retangulares faltando em degraus (o fundo no lugar).
- Causa provavel: nenhuma barreira entre desenhar num alvo e um draw seguinte amostrar esse alvo
  (o jogo faz flush/espera por eventos PM4 que nao traduzimos); com o cache de tiles da Maxwell a
  leitura pega blocos ainda nao escritos e o cache de texturas pode ter texels velhos.
- 183b0b87: alvo com draw desde a ultima barreira -> dkCmdBufBarrier(Fragments, Image) antes de ser
  lido (inclui a copia de feedback); epoca por barreira e por frame; contagem por frame no log.
  dk_no_zcull apagado (Zcull nao era a causa).
- 183b0b87 no menu: 23 barreiras de leitura de alvo por frame; rosto ainda falha (usuario).
  Perfil de CPU (log 188): pontos mais quentes sao laços de espera do jogo: FUN_0019b5d0 (despacho
  de tarefas paralelas; gira ate o lote terminar) ~9% e FUN_001a5e30 (while(*p) {}) ~5.5% dos 3
  nucleos; o recompilador ja cede a vez a cada 4096 voltas (x64_spin_yield).
- 360baab1: barreira de fragmentos tambem antes do blit 2D de apresentacao (e do blit de resolve),
  que liam o ultimo alvo sem esperar os draws/tiles.
- 360baab1 + "flush 0": rosto ainda falha. 009c0b06 ("capture N"): 12 + 32 frames capturados no
  menu (alvo do rosto 0x2c345f0000 fmt 47 e composicao 0x2c335f8000), 44 de 44 limpos; com taxa de
  ~1/16 a chance disso seria ~6% -> o defeito some quando cada frame e esperado (WaitIdle) e o jogo
  vai no passo do SD: corrida de tempo.
- 40412886 (nao instalada): live_cmd "syncframe 1" (WaitIdle apos cada present: a GPU nao sobrepoe
  frames) e "slowmo <ms>" (frames espacados sem esperar a GPU: o jogo nao escreve o proximo frame
  enquanto gravamos este) para separar as duas corridas.
- 40412886: syncframe 1 e slowmo 250 nao tiram a falha (nao e corrida GPU/GPU nem jogo/gravacao).
  Usuario: "como se a textura ou objeto se sobrepusesse", serrilhado nas conexoes (720x408 sem AA).
- Nas 32 capturas do menu: falha no frame 7947 so no buffer de tela 0x2c32e00000 (720x408 fmt 28,
  com a UI; o outro e 0x2c32608000): metade esquerda do rosto trocada pelo ceu, bordas serrilhadas;
  o alvo do rosto (0x2c345f0000) e a composicao (0x2c335f8000) do mesmo frame estao perfeitos ->
  um draw da passada final (composicao -> buffer de tela) usa algo errado as vezes.
- c1b76f87: "capture N" tambem tracea cada frame (todos os draws com programa, alvos, profundidade,
  texturas e amostras) para comparar o frame com falha com um bom.
- c1b76f87 "capture 32" com trace: 29 frames gravados (com dumps de texturas) e o console travou
  (sys-botbase sem resposta). Nenhuma falha nesses 29. Do trace (frame 1550) a montagem do menu:
  3 buffers de video (0x7b7608000, 0x7b7e00000, 0x7b85f8000) em rodizio, o cenario desenhado
  direto neles; Kratos: pre-passada (draws 4-35, so profundidade em db 0x7bb5d0000), draw 36 (prog 4)
  copia essa profundidade para a db da tela 0x7c4730000 por exportacao de profundidade (amostrando
  0x7bb5d0000), passada EQUAL no HDR 0x7b95f0000, draw 73 (prog 5) cola o HDR no buffer de video sem
  profundidade, e os draws 74-101 (fundo/nevoa, LEQUAL contra 0x7c4730000) e 138-320 vem por cima.
  O rosto trocado pelo ceu = fundo desenhado por cima onde a profundidade copiada estava errada.
- 0d0efd5e (instalada): trace de capture N sem dumps de texturas (mais leve).

## Sessao 194 (0d0efd5e) — capturas com trace nunca mostram a falha; cache de traducao cortado
- 3 lotes de 16 frames com trace (+29 da sessao anterior): nenhuma falha no rosto; sem trace, 1 em
  32. O trace poe um relatorio SamplesPassed por draw, e o deko3d emite TiledCacheFlush depois de
  cada relatorio -> suspeita no cache de tiles (binning) da Maxwell.
- Bug achado: OpenTranslationCache para no primeiro registro cortado (jogo fechado/console travado
  durante a gravacao) e o arquivo continua aberto para acrescentar: os registros das sessoes
  seguintes ficavam depois do corte e nunca eram lidos -> programas traduzidos de novo a cada inicio
  ("teve que refazer no inicio"). Correcao: o arquivo e cortado no ultimo registro inteiro ao abrir.
- c996ff70 (nao instalada): correcao do tcache + live_cmd "tileflush N" (1 TiledCacheFlush ao trocar
  alvos, 2 barreira Tiles ao trocar alvos, 3 TiledCacheFlush depois de cada draw, 4 depois de draws
  que escrevem profundidade); gow3_dk_ext.cpp ganhou gow3dk_tiled_cache_flush (metodo 0x3E0).
- tools/shadercache.py <ip> status|pull|push: copia dos caches (tcache*.bin e dksh/*.dksh) no PC
  (out/shadercache/) e volta para o Switch pela rede.
- sys-botbase parou de responder depois de uma listagem recursiva da pasta game/ (interrompida).
- 17/11: c996ff70 instalada. Apagados no SD: Makefile, gow3_switch.elf, shader_cache.bin (GL),
  last_vs/ps.glsl, tcache_s0.bin, tcache_s2_ldg.bin, dump_glsl (flag que gravava todo GLSL novo).
  Faltam as pastas source/, build/, bin/ (GL), glsl/ (muitos arquivos: por MTP). O pull do
  shadercache pelo sys-botbase foi interrompido: transferencias em massa travam o sys-botbase, o
  Ultrahand e o controle do fan do usuario -> copias grandes so por MTP.
- c996ff70 no menu: "tileflush 3" (TiledCacheFlush apos cada draw) NAO tira a falha. A diferenca
  restante dos frames tracados e o relatorio SamplesPassed por draw (semaforo no Crop).
- 9f6e346f: o trace de "capture N" sem contadores por draw e so com dumps dos alvos RGBA8 (os buffers
  de video): o defeito deve voltar a aparecer nas capturas, agora com o trace de cada draw.
- Hipotese de trabalho: a copia de profundidade do Kratos (draw 36, prog 4, exporta profundidade
  amostrando 0x7bb5d0000 para a db da tela) sai errada em alguns blocos as vezes, e os draws
  138-159 (LEQUAL, escrevem cor/profundidade no buffer de video) ou o fundo passam por cima do rosto.

## Sessao 196 (9f6e346f) — rosto pego: a pre-passada escolheu a variante errada do shader
- Lotes de 16 frames com trace leve: falha no frame 9411 (buffer 0x735cdf8000): a pele do rosto some
  num bloco em degraus e aparece o olho por tras.
- Trace: em 79 frames, cada objeto da pre-passada usa sempre o mesmo programa (stride 28 -> prog 13,
  stride 40 -> prog 14), menos nos frames 9411 e 9414: o objeto do rosto (ib 0x6640677478, 1932
  indices, stride 28) foi com o prog 14. O V# lido depois em BindVertexInputs tinha stride 28 (o
  certo): a leitura do walker para o ProgramSpec pegou os dados do objeto anterior (stride 40).
  O jogo ainda escreve o pacote do draw (FUN_000dbaa0, buffers duplos) depois de enviar o command
  buffer; a thread de GPU traduz assim que recebe o envio e as vezes le antes.
- 3f29bf01 (instalada): um envio so e processado quando o proximo item (envio ou flip) chega, ou
  apos 30 ms (live_cmd "defer 0|1"; contagem no [GPU TEMPO]).
- 3f29bf01 (defer): o rosto ainda falha, "sempre quando o personagem se mexe". WAIT_REG_MEM no menu:
  0x7352400028 func 4 (!=) ref 0/1/2 em rodizio, liberados em 2-18 ms (funcionam).
- Nova build: ValidateVariant — para familias com variantes, depois do GetProgram os infos do
  programa sao relidos (walker de novo), a especializacao recalculada com eles e, se diferir, usado o
  programa daquela especializacao (log "variante corrigida", contagem a cada 300 frames;
  live_cmd "varcheck 0|1"). defer volta a 0 por padrao.

## Sessao 198 (ae1e57b9) — rosto do Kratos corrigido
- Usuario: olhou por bastante tempo, sem falhas. Log: "variantes conferidas ~10.800, corrigidas 54-92,
  draws pulados 0" a cada 300 frames no menu (sempre prog 13 <-> 14); menu 40 fps.
- Causa: o jogo ainda escreve o pacote de descritores de um draw enquanto a thread de GPU o le; a
  primeira leitura (ProgramSpec) as vezes pega o objeto anterior. ValidateVariant rele e usa o
  programa dos dados que serao ligados. Obs.: a leitura concorrente com o jogo pode afetar outros
  dados (tecido das saias?); o sincronismo certo com o jogo ainda nao foi entendido.
- Copia de seguranca por MTP (DBI): out/shadercache/tcache.bin (14.7 MB, ja cortado no ultimo
  registro inteiro) e dksh/ (16.863 modulos, 170 MB) em 2 min. Apagados por MTP: rtdump/ (837
  arquivos de captura) e glsl/; source/, build/, bin/ ja nao existiam.

## Sessao 199 (ae1e57b9) — saias ainda pulam; linha de 1 px; carregamento de shaders lento
- Log: "1052 modulos lidos antes (5597 KB) em 93718 ms": os modulos dksh/*.dksh lidos um a um no
  inicio, a fila de compilacao parada atras; 150 programas do cache e 162 traduzidos (os registros
  depois do corte do tcache, perdidos uma vez).
- d4f7857d (nao instalada): pacote de modulos sdmc:/switch/gow3/dksh_pack.bin/.idx (indice lido no
  inicio; leitura por fseek; os novos compilados vao para o pacote); tools/shaderpack.py monta o
  pacote no PC a partir de out/shadercache (arquivos + pacote vindo do Switch). Blit de apresentacao
  com uma linha a menos (a linha azul/branca de 1 px embaixo era a linha alem dos 405 da imagem).
- 17/11: 154 modulos novos trazidos do Switch por MTP; pacote com 17.017 modulos (137.9 MB) enviado
  (dksh_pack.bin/.idx, conferido); d4f7857d instalada pelo sys-botbase (o MTP do DBI nao sobrescreve).
- d4f7857d no inicio do jogo: saia do Kratos pulando nao muda com vcache 0 nem occl 0 (religados).
  Suspeita restante: a paleta de ossos (constantes) do tecido lida pela thread de GPU fora do quadro
  certo (o jogo escreve a pose de um frame enquanto lemos a de outro) -> pose oscilando entre frames.
- Usuario: a linha do rodape diminuiu mas continua, ondulando com efeitos de tela (ataque do mini
  boss). Nova build: apresentacao com 3 linhas a menos (402 de 408): as linhas 405-407 (padding do
  alvo do PS4, 1080-1087) entram nas ultimas linhas pelos filtros de tela cheia do jogo.
- Prioridade do usuario: desempenho (a saia e detalhe). Pediu aviso antes de tarefas grandes de
  escrita de codigo (para trocar o modelo).

## Sessao 200 (fa6335b5) — pacote de modulos funcionando; analise dos shaders caros
- Log: "pacote de modulos: 17029 modulos indexados", "2154 modulos lidos antes (12368 KB) em
  1193 ms" (era 93.7 s); 13 programas do cache, 1 traduzido.
- Desmontagem (envydis gm107, codigo apos o SPH de 0x80) dos modulos mais caros do inicio do jogo:
  VS e216026c (prog 17, 8.3 ms em 12 draws): 702 instrucoes, fmul 164 + fadd 128, NENHUM ffma;
  VS 4fb70703: 896, fmul 211 + fadd 164, 0 ffma; VS da pre-passada 5435f883: 284, fmul 69 + fadd 57,
  0 ffma. Causa: "precise" em toda operacao dos VS (so os PS perderam o precise no log 158) -> sem
  contracao em FMA. As leituras sao quase todas ld c4[...] (constantes indexadas) e ld a[...]
  (atributos): poucas leituras de memoria global.
  PS fb90635d (prog 50, 226 regs): 894 instrucoes, 155 mufu, 75 rro (seno/cosseno), 25 tex.
- Possivel ganho: FMA nos VS (precise so na cadeia de gl_Position) -> ~15-20% menos instrucoes de VS;
  com o bias EQUAL->LEQUAL (16) talvez ate sem precise nenhum.
- 775042ed (instalada): flag sdmc:/switch/gow3/dk_vs_noprecise tira o precise dos VS (tcache proprio
  tcache_vsnp.bin; modulos novos vao para o pacote). Protocolo: medir Hades sem a flag, criar a flag,
  reabrir (retraducao de tudo uma vez), medir Hades de novo e olhar se a passada EQUAL abre buracos.
- Referencia (775042ed, sem a flag), vista de Hades: 11.1 fps (90 ms), cerca em ~84-90 ms; GPU por
  passada 87.2 ms: principal 64.1 (1203 draws), pre-passada 8.0 (1201 draws).
- Com dk_vs_noprecise, mesma vista de Hades (fila de compilacao vazia): 12.0-12.2 fps (83 ms), GPU por
  passada 80.9 ms: principal 56.8 (era 64.1, -11%), pre-passada 9.1 (era 8.0); cerca em ~78-84 ms
  e a gravacao terminando em ~65-77 ms: CPU e GPU quase empatadas. Captura sem buracos visiveis.
- Usuario: nenhum defeito visto. Build seguinte: VS sem precise por padrao (dk_vs_precise volta ao
  antigo). Proximo: o walker SRT (~9 ms de CPU por frame) — tarefa grande, o usuario pediu aviso.

## Sessao 201 — walker SRT em planos
- xbyak_interp.cpp: SrtWalkerRun converte cada programa do walker, na primeira execucao, num plano
  (ponteiros pai+offset, copias ponteiro+origem->destino) quando ele so tem as formas que o gerador
  do shadPS4 emite para offsets constantes (push/pop rdi, mov rdi,[rdi+K], mascara de 48 bits,
  mov r10d,[rdi+K], mov [rsi+D],r10d). Execucao direta: uma checagem de leitura por ponteiro e por
  faixa do nivel, em vez de decodificar e checar cada dword. Offsets calculados seguem no
  interpretador. As 4 primeiras execucoes de cada plano sao conferidas palavra a palavra contra o
  interpretador; diferenca = volta ao interpretador para sempre. Planos em mapa global com mutex
  (thread_local nao e confiavel aqui, log 149); a chave e o endereco do programa (nunca liberado).
- Teste no PC (scratchpad wt/test.cpp, memoria abaixo de 1<<40 como no console): 1800 execucoes de
  300 programas aleatorios (raizes, filhos, ponteiros ilegiveis) = 0 diferencas.
- Linha de tempos do [deko3d]: "walker SRT: N por plano, M interpretados por frame (K recusados)".
- 75ab92cc (instalada). Referencia em Hades (08435d97/775042ed sem precise): subfases ProgramSpec
  13.9 ms e RefreshFlatBuf 10.3 ms por frame (as duas rodam o walker), "programa" 18.3 ms.
- 75ab92cc em Hades: ProgramSpec 13.9 -> 6.3 ms, RefreshFlatBuf 10.3 -> 2.7 ms (-15 ms de CPU por
  frame); 3116 execucoes por plano por frame, 0 interpretadas, 0 planos recusados; 12.0 -> 12.7-13.0
  fps; GPU 75.7 ms. Usuario: "reflexos de fogo um pouco estranhos" — build seguinte com
  live_cmd "walker 0|1" para comparar (se nao for o walker, testar dk_vs_precise).
- Reflexo "girando sobre o proprio eixo" nas pedras a esquerda e sob o braseiro (Hades): igual com
  "walker 0" -> o walker esta inocente. Proximo: reabrir com dk_vs_precise (VS com precise de volta).
- "Camada preta": capturas mostram retangulos escuros de bordas retas sobre a cena perto do braseiro,
  o fogo some dentro deles; igual com walker 0, dk_vs_precise, vskip 0, varcheck 0 (nao e regressao
  desta sessao). Hipotese: o resolve MSAA (gow3_dk_draw, ColorControl Resolve) e um dkCmdBufBlitImage
  de alvo sRGB (fmt 47) para RGBA8 (fmt 28; 3 alvos 720x408 com "0 draws" e 0.6 ms cada); o 2D engine
  converte sRGB->linear e o efeito de calor amostra a copia como sRGB -> escurece duas vezes.
  Build seguinte: resolve copia bits (fonte vista no formato do destino), live_cmd "rawresolve 0|1",
  log das 8 primeiras conversoes de formato. dk_vs_precise renomeado para .off (VS sem precise volta).
- 739df446 (resolve com bits copiados) instalada. Usuario avancou alem de Hades (HDS125, ~19 fps,
  GPU 26 ms) e o jogo caiu em t=912 s: [CRASH] Other em _free_r (pc_elf 0x1b2ac34, far
  0xfffffffffdef65e0) = heap do newlib corrompido; heap livre 1094 MB, programas 608-610 recem
  compilados. O historico de RVAs e global (import 26 = _FSin em laco) e nao identifica a thread.
  crash.txt ja tinha um crash anterior do mesmo tipo (_dtoa_r, far 0x3400000045) de outra sessao.
  Log salvo em .logs/crash_hds125_739df446_gow3.log.
- 19e4daa6 (instalada): o crash handler grava em crash.txt "pilha do host": enderecos de retorno
  (palavra apos BL/BLR) achados nos 32 KB da pilha da thread que caiu -> quem chamou o free.
- 19e4daa6 no braseiro: retangulos escuros sumiram com rawresolve 1 E com rawresolve 0 (capturas e
  30 s de observacao do usuario) -> o resolve sRGB NAO era a causa. Eles so apareceram na sessao com
  dk_vs_precise (VS com precise, cache antigo tcache.bin); no padrao atual nao aparecem. O "reflexo
  girando" nas pedras e do jogo original (usuario conferiu no PS4). rawresolve ficou 0 nesta sessao;
  decidir o padrao depois de ler no gow3.log os formatos dos resolves ("[deko3d] resolve ...").

## Sessao 203 — buffers de vertices estaveis; revisao dos repositorios
- Log da sessao do braseiro: nenhum "[deko3d] resolve ... fmt" -> nenhum resolve entre formatos
  diferentes; rawresolve volta a 0 por padrao (sem efeito observado).
- a27a59af (instalada): CachedRangeFor amostra menos as faixas estaveis: apos 30 checagens iguais a
  cada 2 frames, 120 -> 4, 480 -> 8 (live_cmd "vstable N", 1 = como antes). Medida: 7.2 ms/frame em
  Hades, ~3300 SampleSum por frame (~2 us cada, leituras espalhadas). Contador "faixas estaveis sem
  amostra" na linha de tempos. Risco: faixa reescrita no lugar depois de muito tempo estavel aparece
  ate N frames atrasada.
- Repositorios (third_party/_ext atualizados; novos: ACGC-Switch-Port, katamari-nx, SwitchWakerHD,
  sa2-nx; nfsmw-nx sem a branch deko3d-implementation nos docs): renut_nx_ultimate_base ports 143-157
  (tw2de: "store cards" = cada store do codigo gerado marca a pagina de 4 KB; vertices/indices/texturas
  validados por elas em vez de hash; faixas dinamicas "quietas" voltam ao cache); sa2-nx: ZCULL/
  compressao ja cobertos, "thread_local e uma chamada de funcao no Switch", "alvo de profundidade menor
  que o de cor = excecao de GPU no Maxwell"; mkdd v2.0: perfil das janelas lentas, nao da media; lock
  segurado durante leitura do SD. SpartanPort ate b358431: launcher/HDR/QTE automatico do PC, nada
  para o renderer do Switch.
- a27a59af em Hades (60 s por estado): vstable 8 -> 13.2-14.0 fps, submit 45.1 ms, CachedRangeFor
  4.1 ms, BindVertexInputs 7.9, 2538 faixas estaveis sem amostra por frame; vstable 1 -> 12.6-12.8 fps,
  submit 49.9, CachedRangeFor 8.0, BindVertexInputs 11.3. Ganho ~4.8 ms de CPU, +6-8% fps.
  Resto do CachedRangeFor (~4 ms): ~5800 buscas no unordered_map por frame + ~800 SampleSum.
- Baus de orbes (capturas f13757/f14402, alvo de cena 0x5b627f0000): de longe a tampa vira um bloco
  vermelho chapado; de perto normal. SamplerFor ignorava min_lod/max_lod/lod_bias do S# (e a chave do
  cache de samplers descartava a metade alta de raw0, onde ficam min/max_lod). e03965c7 (instalada):
  lodClampMin/Max e lodBias como o shadPS4 (texture_cache/sampler.cpp); live_cmd "samplerlod 0|1"
  (vale para samplers novos).
- e03965c7 nos baus: com e sem samplerlod a frente do bau fica um painel rosa chapado de longe (a
  "parede"); samplerlod 1 deixa as texturas mais nitidas (lod_bias do jogo); FPS igual (19 fps, cena
  limitada pela CPU). ACHADO: g_texture_max_dim = 256 por padrao (log: "lado maximo 256, orcamento
  192 MB", 71 MB residentes): toda textura do jogo e carregada com no maximo 256 px de lado (explica
  "o fundo mais bonito que as coisas perto" e os detalhes que somem de longe). Teste: tex_max_dim 512
  e tex_budget_mb 384 no SD (lidos ao abrir). Obs.: com mips cortados, min/max_lod do S# ficam
  deslocados pelos niveis pulados (nao corrigido).
- Com tex_max_dim 512 / budget 384: texturas visivelmente mais nitidas (out/comparacoes/
  texturas_256_vs_512.jpg), FPS igual na cena dos baus (~19, GPU 41-47 ms); a "parede" do bau continua;
  a AGUA SUMIU e o retangulo preto piscando voltou. Rare lines: "ponteiro distante" programas 11 e 43,
  V# 0xd1af8dd80 "legivel com dados, fora dos mapeamentos" (mantido). Teste seguinte: arquivos
  renomeados para .off (volta a 256) para ver se agua/retangulo dependem do tamanho das texturas ou do
  lancamento (ASLR do heap).
- Causa da agua (3 lancamentos comparados): o motor guarda ponteiros como offset de 32 bits a partir
  da arena de 1090 MB e os refaz como arena + (u32)(p - arena). Lancamento A: arena 0x8cd000000, bloco
  0x664a0fe014 -> V# 0x94a0fe014 (confere exatamente). Blocos pequenos do malloc do jogo vem do heap do
  host, cuja base muda a cada abertura (ASLR); a regiao de stack tambem (0x89a.., 0xce14.., 0x17516..).
  Quando o V# cai em memoria legivel com dados (a propria arena, lancamento C) o ResolveStream o mantinha.
- 92dfb9fc (instalada): switch/gpulib/shim/gow3_guest_blocks.cpp registra todo bloco vivo do
  guest_heap_alloc (mapa inicio->fim, mutex); ResolveStream, sem mapeamento direto, escolhe a janela de
  4 GB cujo endereco cai num bloco do jogo (k=0 incluso) antes das heuristicas. live_cmd "blocks 0|1".
  Memo invalidado quando um bloco >= 4 KB e liberado. tex_max_dim 512 / budget 384 reativados.
- Comparacao para o usuario: out/comparacoes/texturas_antes_depois_zoom.jpg (baus + estatua, 3x).
- Obs.: _FSin e chamado ~140 mil vezes/s pelo despacho de imports (memset 94 mil/s, memcpy 68 mil/s):
  candidato a chamada direta no codigo recompilado.
- Lancamento D (92dfb9fc, 512): agua sumida e retangulos de novo; "bloco do jogo" so achou V# do
  programa 43 dentro de blocos (k=0): nao era a agua. Layout D: pilha principal em +1406 MB (fatias
  1374 e 608 MB) -> pool da GPU (1938 MB) na regiao ASLR (memoria de codigo), arena 1090 MB na regiao
  de stack. Mesmo arranjo de A e C. Lancamento B (bom, sem retangulos): pilha em +43 MB, fatia de
  1970 MB -> pool na regiao de stack, arena na ASLR. O pool so cabe na regiao de stack quando a pilha
  principal fica a menos de ~110 MB de uma ponta: o arranjo depende do sorteio do kernel.
  (O anel de upload cheio no log D foi o teste "vcache 0".)
- fe790bb4 (instalada): toda reserva sob demanda >= 100 MB (pool, arena, 128 MB, arenas de 512 MB)
  vai sempre para a regiao ASLR como memoria de codigo: um arranjo so em todo lancamento.
  sdmc:/switch/gow3/mem_stack_region volta ao antigo. Se a agua sumir sempre agora, o culpado e o pool
  na memoria de codigo; se aparecer sempre, era a arena na regiao de stack.
- fe790bb4: usuario testou 2 lancamentos: agua aparece e sem retangulos pretos (1 shader compilado no
  segundo, rapido). Causa confirmada: arranjo de memoria sorteado por lancamento.
- fe790bb4 + texturas 512 na vista de Hades: 13.6-14.5 fps (antes 13.2-14.0 com 256), GPU 69.7 ms
  (era 72.4): passada principal 51.1 (53.7), pre-passada 3.45 (7.3); submit 46.4, esperando o jogo 14.0.
  As texturas de 512 nao custaram nada mensuravel.
- 3b41ce12 (pronta, nao instalada: jogo aberto): GuestTextureDescriptor amostra menos as texturas
  estaveis (mesma escala de vstable: 30 -> 2 frames, 120 -> 4, 480 -> 8); texturas ja vistas
  reescritas (videos), atlas pequenos sem compressao e as da verificacao densa seguem todo frame; a
  verificacao densa passa a contar frames desde a ultima (dense_at) em vez de (frame + fase) % 64.
  live_cmd "tstable N"; contador "amostras de texturas estaveis puladas".
- Usuario: dois nucleos perto de 90%, um em ~70%. Dados (log water_92dfb9fc): perfil com 9-11% ocioso
  nos 3 nucleos; esperas na trava HLE 148-295 ms/s (soma dos hosts); ~11,7 mil trocas de thread guest
  por segundo; sceKernelUsleep ~13 mil/s; nucleo 1 tem a thread de render (prio 0x2B, ~65% dele).
  Imports mais chamados ja sem a trava (sin, memset, memcpy, mutex, Gnm); sceKernelGetProcessTime
  (4J2sUJmuHZQ, ~9 mil/s) ainda com a trava. Proximo: medir quem espera e quem segura a trava.
- 3b41ce12 em Hades: tstable 8 vs 1: submit 43.2 vs 47.3 ms, texturas 7.6 vs 9.1 ms; FPS igual
  (~14, limitado pela GPU ~70 ms).
- Usuario: com 3b41ce12 (arranjo fixo), um lancamento com agua e o seguinte sem agua + retangulos:
  ainda depende do lancamento. Hipotese: T# (texturas) tambem guardados como offset de 32 bits e
  refeitos com volta de 4 GB; o renderer so corrigia V#. cf5b6c22 (pronta): ResolveTextureAddress —
  alvo/imagem de compute com os mesmos 32 bits baixos; senao memoria do jogo (mapeamento direto, bloco
  do malloc, regiao sob demanda) fica; senao a janela de 4 GB mais proxima que seja mapeamento direto.
  Log "[deko3d] T# distante" (24 primeiros); live_cmd "twin 0|1".
- Log ruim (3b41ce12, .logs/bad_3b41ce12_gow3.log): com o arranjo fixo, os enderecos da memoria de
  codigo sao sorteados a cada reserva (arena 0x70a1000000, pool 0x45b3600000, 128 MB 0x2dce000000):
  as distancias entre os blocos variam por lancamento. cf5b6c22 instalada.
- cf5b6c22: 1 de 3 lancamentos com agua; nenhum "T# distante" (texturas nao eram). Captura do quadro
  ruim (.logs/bad_cf5b6c22_trace_gow3.log, f6643): agua = programa 269 (cena 0x50e5bf0000,
  profundidade 0x50f18a0000, normais 1024/512, imagem de compute 64x32), vb0 = 0xc2e28a000 DENTRO da
  arena do motor (0xc00e00000, 1090 MB), so zeros; vb1 no pool ok. ResolveStream: sem candidato kind 1,
  e o passo dos blocos achou k=0 (a arena e um bloco registrado). O bloco real e memoria flexivel
  (sceKernelMapNamedFlexibleMemory, dmap com phys ~0), que gow3_direct_map_at excluia.
- 941dcf2f (instalada): gow3_direct_map_at devolve 3 para memoria flexivel; ResolveStream prefere
  direto (1) > flexivel (3) > pool sob demanda (2), o mais proximo dentro do tipo; acertos k=0 em
  bloco do jogo nao gastam mais as 32 linhas de log.
- 941dcf2f: 1 de 2 com agua; o segundo com "retangulos" que sao TRIANGULOS gigantes escuros (posicoes
  de vertices erradas). Captura (.logs/bad_941dcf2f_trace_gow3.log): programa 43 (particulas, 24
  vertices, blend) tem os streams DENTRO da arena (0x38e5400000) e corretos; o atalho window_shift da
  janela 0x38 (-16 x 4 GB, achado para outro V#) movia alguns deles para um bloco direto -> lixo. Agua
  (269): o oposto, V# cai na arena com zeros e o dado esta noutro bloco. Pelo endereco nao da para
  distinguir: adivinhar a janela nao e confiavel.
- 9836114b (instalada): regiao proxima — o span de memoria de codigo da arena (1090 MB) ganha 896 MB
  logo depois dela; guest_heap_alloc de 64 KB a 128 MB (malloc, MapDirect pequeno, memoria flexivel)
  vem de la (near_alloc, first fit com lista livre ordenada; header raw = inicio|1, pad = tamanho).
  Inicio da arena ao fim da regiao: 1986 MB < 2 GB -> os offsets relativos de 32 bits do motor nao dao
  volta. ResolveStream: endereco dentro de memoria sob demanda (arena, regiao proxima, pool) fica onde
  esta. sdmc:/switch/gow3/mem_no_near desliga. Log "[MEM] regiao proxima: ...".
- 9836114b: usuario, 4 lancamentos sem nenhum erro (agua presente, sem triangulos). Log: "[MEM] 1090 MB
  ... seguida da regiao proxima de 896 MB", nenhum "ponteiro distante". Testes curtos (logo apos o save).
- a6f1bb04 (instalada): watchdog mostra a trava HLE por local ("esperada por"/"segurada por", ms/s e
  vezes/s, imports pelo nome; escalonador/retomada/thread de GPU), e o uso da regiao proxima;
  sceKernelGetProcessTime sem a trava.
- Discussao: clocks ja no maximo oficial e estaveis; gow3_android = fork do SpartanPort com FEXCore
  (x86 -> ARM em tempo real) + shadPS4/Vulkan (Turnip), nada aplicavel direto; tw2de_nx (Witcher 2, 360,
  plume/deko3d): build PGO + LTO ("Best performance") — candidato para o codigo do jogo.
- d9114c00: live_cmd "clock cpu|gpu|mem MHz" (taxa permitida mais proxima abaixo; mantida pelo
  watchdog) para medir a sensibilidade a cada clock abaixando-o.

## Sessao 206 — travamento total em d9114c00 (t=90 s)
- Sem [CRASH]; status.txt e gow3.log param juntos em t=90 s (o watchdog tambem parou: nem a linha
  "[WATCHDOG] t=90s" saiu). status: gpu "submit (render: draw)", fila 1; nucleo 0 brbDriver em
  f_0x2e4ed0, nucleo 1 WorkerThread1 em f_0x1e3aa0, nucleo 2 WorkerThread2 em svcArbitrateLock.
  Log salvo em .logs/hang_d9114c00_gow3.log. Causa nao provada. Suspeitos novos desta build: o watchdog
  tomando s_near_lock; near_alloc escrevendo o header (pode faltar uma pagina sob demanda) e logando
  com s_near_lock na mao; dmap_release segura s_dmap_lock e chama guest_heap_free -> near_free
  (s_near_lock), enquanto a thread de GPU espera s_dmap_lock em ResolveTextureAddress.
- Dados da trava HLE (antes do travamento, ~60 s): "outros" 85-94 ms/s esperando (128 mil vezes/s:
  o escalonador e esperas internas), sceKernelUsleep (1jfXLRVzisc) SEGURA a trava 123-138 ms/s
  (8 mil vezes/s); Ajm (audio) 14-15 ms/s; regiao proxima 204 MB em 27 blocos.
- 880f88a3 (instalada): near_alloc so mexe na lista com a trava (header, zeragem e logs depois);
  watchdog le os contadores da regiao proxima sem trava.
- 880f88a3: crash em _free_r (far 0x18) em t=358 s, na thread de traducao: pilha do host (o recurso
  novo funcionou) TranslateMain -> PrepareProgram -> ProgramSpec -> FindSamplerUnits/string ->
  malloc/free. CAUSA: ProgramSpec roda na thread de GPU (draws) E na de traducao (PrepareProgram,
  linhas 1931/2520/2629), e seu memo era um static unordered_map sem trava (desde o specmemo,
  sessao 187): rehash concorrente corrompe o heap. Os crashes de free/dtoa coincidem com shaders
  novos compilando. Log .logs/crash_free_880f88a3_gow3.log.
- 4522963d (instalada): memo do ProgramSpec com std::mutex; g_flat_done so escrito pela thread
  de GPU (threadGetSelf comparado com o da primeira chamada de gow3_dk_draw).
- 4522963d: usuario jogou do inicio ate Hades sem crash; agua ok, sem retangulos. Inicio com muitos
  inimigos < 10 fps; travadas de compilacao de shaders em areas novas.
- Sensibilidade aos clocks na vista de Hades (55 s cada, abaixo do maximo, depois restaurado):
  base 768/1600: 13.4-13.9 fps, GPU ~72 ms; memoria 1331 (-17%): 12.4-12.6 fps (-9%), GPU ~75.5 ms
  (+5%); GPU 614 (-20%): 10.0-10.4 fps (-26%), GPU ~95.5 ms (+33%). A GPU e limitada pelos proprios
  nucleos/clock, pouco pela memoria. Extrapolando: GPU 921 -> ~60 ms e CPU volta a limitar (~16 fps,
  +15-18%); memoria 1862 -> ~+3-5%.
- Trava HLE (4522963d, sessao limpa, .logs/lock_4522963d_gow3.log): espera real 71-85 ms/s no total
  ("outros"/escalonador 36-53, sceKernelUsleep 4-11, Gnm yvZ73uQUqrk 4-7, Ajm ~3). O "segurada por
  sceKernelUsleep" 148-160 ms/s (8 mil/s) e artefato da medicao: inclui o tempo em que o host fica
  ocioso no condvarWaitTimeout do escalonador (a trava e liberada ali sem lock_released). Conclusao:
  a contencao real e ~2,5% dos 3 nucleos; o nucleo a ~70% fica ocioso por falta de trabalho pronto
  (thread main fixa no host 0, workers dormindo em usleep). O caminho para a CPU do jogo e deixar o
  codigo do jogo mais rapido (PGO), nao a trava.
- Travadas de shader: as threads de traducao (0x2A) e de UAM (0x2B) rodavam ACIMA das threads do jogo
  (hosts 0x2C) no nucleo 2; cada programa novo leva 100-500 ms (UAM ~500 ms) e segurava o host 2.
  E 8 redos por sessao ("traduzida com outros descritores") eram feitos na thread de GPU (70-370 ms).
- f9bfc766 (instalada): traducao e UAM com prioridade 0x2E (abaixo dos hosts), mascara de nucleos 0-2
  (o kernel as leva ao nucleo ocioso); live_cmd "cprio N"; o redo volta para a thread de traducao com
  os registradores do draw (ate 2 vezes; o terceiro e feito na thread de GPU como antes).
  Esperado: sem travadas, objetos novos aparecendo um pouco mais tarde.
- Area dos ~10 fps (inicio, muitos inimigos), f9bfc766: 10.9-14.8 fps; GPU so 30-37 ms; render: submit
  27.4 ms, ESPERANDO O JOGO 49.1 ms por frame -> limitado pela CPU do jogo. Perfil (perfil.txt,
  35559 amostras, ocioso 14.8%): main 24.8% (~75% de um nucleo): f_0x1a5e30 3.9% = laco de espera
  "while (*(u32*)rdi != 0)" (main esperando os workers), f_0x19b5d0 3.0%, svcArbitrateLock 2.8%,
  x64_dispatch 1.6%, svcSendSyncRequest 1.2%; workers 36% (f_0x1e08c0 9.0% no total, f_0x1e3aa0,
  f_0x214ef0: matematica vetorial), brbDriver 15%. Proximo para cenas de CPU: PGO do codigo do jogo.
- f9bfc766: usuario — travadas de shader diminuiram (shaders "+10" na fila diminuindo aos poucos),
  FPS mais linear com uma pequena queda durante a compilacao.

## Sessao 208 — PGO do codigo do jogo
- switch/Makefile: PGO=gen (build_pgogen, gow3_switch_pgogen.nro; -fprofile-generate=/switch/gow3/pgo
  -fprofile-update=single so em source/game/*.c e x64ctx.c; link com -fprofile-generate) e PGO=use
  (build_pgouse; -fprofile-use=out/pgo -fprofile-partial-training -Wno-missing-profile
  -Wno-coverage-mismatch). live_cmd "pgo" chama __gcov_dump (+ __gcov_reset). tools/pgo.py pull
  traz os .gcda (renomeando #build_pgogen# -> #build_pgouse#).
- PGO=gen: build em ~3 min; NRO 42 MB (normal 35.6), .bss 32 MB (contadores). 238b0ca2 instalada como
  gow3_switch.nro (out/builds/A103_pgogen_238b0ca2.nro). Normal sem PGO: f9bfc766.
- 238b0ca2 nao iniciava (console travava): [CRASH] em __gcov_indirect_call_profiler_v4 (far 0x690,
  lr x64_current_ctx) logo no init (f_0x15cdc0): o profiler de chamadas indiretas usa TLS.
  719eb6b0 (instalada): -fno-profile-values no gen e no use (so contadores de arcos).
- 719eb6b0 rodou (13.5 fps instrumentado), mas live_cmd "pgo" nao gravou nada: a referencia weak a
  __gcov_dump nao puxa o membro do libgcov. 763a311a (instalada): gow3_pgo_dump em x64ctx.c (compilado
  com -DGOW3_PGO_GEN no gen) referencia __gcov_dump/__gcov_reset de verdade.
- Usuario: apos morrer, "explosao de luz" e tela quase toda branca; nao consegue passar de um pulo
  (com o build instrumentado, mais lento). A verificar no build normal.
- 763a311a: "pgo" gravou 36 .gcda (1.3 MB) em sdmc:/switch/gow3/pgo apos ~12 min de jogo (t=768 s);
  tools/pgo.py pull -> out/pgo. Usuario: o pulo "nao funciona mais" num ponto simples (morreu, tela de
  "Voce morreu") — nas duas sessoes instrumentadas. Build PGO=use em andamento (build_pgouse).
- 1a tentativa PGO=use falhou: "corrupted profile info" em x64ctx.c (contadores de varias threads sem
  atomicos + reset durante a execucao). Acrescentado -fprofile-correction ao use; recompilando.
- PGO=use com -fprofile-correction: ok em 2.5 min; NRO 37.1 MB (era 35.6). 4eb907ff.
- 4eb907ff (PGO) na area dos ~10 fps: 10.8-13.5 fps, esperando o jogo 52.3 ms, GPU 28-35 ms; perfil
  igual ao sem PGO (f_0x1e08c0 10.1%, svcArbitrateLock 13.8%, main 24.9%). SEM ganho mensuravel: o
  codigo recompilado ja e linear (goto/labels) e o PGO nao muda os laços quentes. O pulo duplo passou
  (era a lentidao do build instrumentado). Volta-se ao build normal; o Makefile mantem PGO=gen/use.
- Proximo: svcArbitrateLock 13.8% das amostras (travas do host, nao a trava HLE que mede ~2.5%):
  descobrir QUAL trava (amostrar o lr/chamador nas amostras dentro de svcArbitrateLock).
- 922f571b (pronta; build normal sem PGO): o perfilador, quando a amostra esta em svcArbitrateLock,
  le lr e 3 enderecos de retorno pela cadeia de fp (thread pausada) e grava
  sdmc:/switch/gow3/perfil_travas.txt (thread, amostras, 4 enderecos pc_elf) a cada 30 s.

## Sessao 209 — GOW3rehooked (cuesta4, GPL-2.0+): hooks de CPU do mesmo EBOOT 1.02
- third_party/_ext/GOW3rehooked (src/patches/hooks.cpp). Pontos que batem com o nosso perfil:
  * f_0x1e08c0 (10% de todas as amostras nas lutas) = jobs da LUT de cor 32^3 (f_0x165ac0 dispara
    32 jobs todo frame em IMG+0x46a5c0 via 0x2c61f0, mesmo com a LUT parada). FillColorLattice: grupo
    com 0 jobs quando o bloco de 0xe0 bytes em effect+0x1b8 e o mesmo do ultimo preenchimento daquela
    metade (effect+0x160 alterna entre metades de 0x20000 de effect+0x1c0).
  * f_0x1a5e30 = WaitJobs (espera o contador do grupo zerar; nosso laco com yield a cada 4096).
  * 0x1a5910/0x1a59d0/0x1a5d70: spinlock da fila de jobs (lock cmpxchg em IMG+0x14ba6e0);
    0x1a5df6: sceKernelSignalSema dentro da trava -> reordenado para soltar antes de sinalizar.
  * 0x1f0f00 FlipArenas (arenas extras para o frame nao esperar a copia da thread de GPU deles).
- 52ffc8d6 (instalada): hook em L_0x16600a (game_012.c) R_rsi = gow3_lattice_jobs(R_rbx)
  (x64ctx.c), live_cmd "lattice 0|1", contagem no watchdog ("LUT de cor: N refeitas, M mantidas").
  scripts/game_hooks.py reaplica hooks depois de regenerar os .c do jogo.
- 52ffc8d6 na area dos ~10 fps: lattice 1 -> f_0x1e08c0 some do perfil (era 10%), mas FPS igual
  (10.7-12.4 vs 11.6-13.3 com lattice 0; esperando o jogo 52.3 vs 50.8 ms): os workers tinham folga.
- perfil_travas.txt (4970 amostras em svcArbitrateLock): praticamente todas em hle_lock (a trava HLE):
  via x64_dispatch (imports de post_np_activity, SceFiosIO, brbDriver, audio, workers em f_0x1a5840 =
  pegar job, main em f_0x1a5d00 = enfileirar) e via preempt (main no f_0x1a5e30).
  CAUSA: sema_signal/cond/mutex/rwlock chamavam wake_all(), que deixa PRONTAS TODAS as threads em
  espera (inclusive as em usleep) -> todas passam pela trava para reconferir e voltar a esperar.
- 3120e1fc (pronta): espera por objeto (GuestThread.wait_on; wait_on/wake_obj): semaforo, mutex, condicao,
  rwlock e sleeps (k_sleep_obj, so o prazo os acorda); esperas genericas (IO, join, equeue, gnm) seguem
  acordadas por qualquer sinal.
- 3120e1fc na area dos ~10 fps: esperando o jogo 41.0 ms (era 50.8-52.3), 11.1-13.8 fps; perfil:
  svcArbitrateLock 11.9% (era 13.6%), ocioso 17.6%. Usuario: menu passou de 40 fps (ja com 52ffc8d6).
  Travas restantes: post_np_activity (f_0x1a91c0), main em preempt dentro de f_0x1a5e30, workers em
  f_0x1a5840 (pegar job), audio (f_0x278560), brbDriver (f_0x280ab0), eop_thread (f_0x1a1430).
- cb2a6b6e (pronta): preempt so cede o host se a trava HLE estiver livre (mutexTryLock); senao continua o
  laco (volta em 4096 voltas).
- Usuario (3120e1fc): MENU EM ~60 FPS (era ~40). Area dos 10 fps: andando ~15 fps, atacando cai bastante.
  cb2a6b6e instalada.
- REFERENCIA DE COMBATE (cb2a6b6e, ~40 s lutando no inicio): media 13.6 fps (janelas 10.7-17.3), pior
  quadro 185 ms, 67 quadros > 100 ms; GPU ~38 ms; submit 26.7, esperando o jogo 46.6 ms. Perfil das
  janelas da luta: svcArbitrateLock 7.1% (era 11.9-13.6%), main 27.5% com 5.6% em f_0x1a5e30
  (esperando jobs, ~20% do tempo da main), workers f_0x214ef0 6.4%, f_0x1e3aa0 4.3%; ocioso 12.1%.
- db8ee97b (pronta): host ocioso gira ate 40 us (sem a trava; s_ready_seq incrementado por
  wake_obj/wake_all) antes do condvarWaitTimeout. live_cmd "hspin N" (us; 0 = dorme direto).
- db8ee97b: rodada 1 (hspin 40) 13.0 fps, >100 ms 57/40 s, esperando o jogo 31.7 ms; rodada 2 (hspin 0)
  teve menos inimigos (18.7 fps): nao comparavel. Intercalado pela rede (12 s por lado): so 1 intervalo
  limpo de cada (live.txt a cada 6 s + latencia do sys-botbase): inconclusivo.
- c3b77e59 (pronta): A/B dentro do jogo — live_cmd "abcmd <s> <cmd A> | <cmd B>" alterna os dois
  comandos a cada <s> s (ticks de 3 s do watchdog) e soma quadros/tempo de cada lado; o total vai na
  primeira linha do live.txt ("A/B [hspin 40]=x fps (N s) [hspin 0]=y fps (M s)"). "abcmd 0" para.
- A/B no jogo (c3b77e59), rodada 1: hspin 40 = 13.95 fps (37 s), hspin 0 = 13.26 fps (30 s).
- Rodada 2 (jogo reaberto, mesma luta): A/B [hspin 40]=14.56 fps (31 s) [hspin 0]=12.89 fps (25 s)
- A/B rodada 2: hspin 40 = 14.56 fps (31 s), hspin 0 = 12.89 fps (25 s) -> giro fica (+5% e +13%).
- 8531982c (instalada): hook do GOW3rehooked 011A5DF6 — em f_0x1a5d00 (enfileirar job) a trava da fila
  (IMG+0x14ba6e0) e solta ANTES de sceKernelSignalSema (L_0x1a5df6) e a troca original em L_0x1a5e09 e
  pulada; a decisao fica em X64Ctx.hook_flag (novo campo no fim do X64Ctx) para um "jobq 0|1" ao vivo
  nao separar as duas metades. scripts/game_hooks.py tem os 3 hooks.
- A/B jobq (8531982c), rodada 1: A/B [jobq 1]=15.27 fps (31 s) [jobq 0]=12.54 fps (24 s)
- A/B jobq rodada 2 (jogo reaberto): A/B [jobq 1]=15.12 fps (31 s) [jobq 0]=15.16 fps (24 s)
- Conclusao jobq: rodada 1 +22%, rodada 2 igual (15.12 vs 15.16) -> efeito pequeno ou nulo; fica ligado
  (correto e sem custo). Combate agora ~15 fps (referencia da tarde 13.6).

## Sessao 212 — funcoes quentes dos workers
- Perfil das lutas mapeado por bloco (pc -> addr2line -> rotulo L_0x...): f_0x1e3aa0: 54% no bloco
  0x1e3d71 = rsqrtps traduzido como 4x "1.0f/sqrtf" escalar; 18% em 0x1e3e21 = volta de laco com o
  contador de spin. f_0x1e3840: 66% em 0x1e39e6 = volta de laco com o contador. O contador
  g_x64_spin_counter era UM global incrementado em toda volta de laco de todas as threads (4840 laços)
  -> a linha de cache pula entre os nucleos a cada iteracao.
- eeb8cc66: contador por thread (X64Ctx.spin_counter; X64_SPIN_POINT e promote_regs.py emitem
  ++ctx->spin_counter); rsqrtps/rcpps de 4 pistas como uma divisao NEON (vdivq/vsqrtq, mesmos
  resultados IEEE; 1181 + 391 locais). Fontes do jogo alteradas por substituicao (promote_regs.py ja
  gera assim numa regeneracao). f_0x1e3aa0 agora tem fsqrt v.4s e nenhum fsqrt escalar.
- Padroes por pista mais comuns no codigo do jogo: mul 19481, add 8254, sub 4939 (o GCC -O2 ja os
  vetoriza: f_0x1e3aa0 36 fmul.4s / 1 fmul escalar), cmpps 1775 (xv_fcmp via double, so em parte
  vetorizado). 3f83ea5c (pronta): cmpps EQ/LT/LE (72/1163/540) como vceqq/vcltq/vcleq (falso em NaN
  como no x86); tambem no promote_regs.py (CMP4_NEON). f_0x214ef0 (37 mil linhas, perfil espalhado,
  sem ponto quente unico): reescrita nativa nao compensa agora.
- 3f83ea5c (contador por thread + rsqrt/rcp/cmpps NEON), luta rodada 1: 15.75 fps de media em 62 s
  (contador "abcmd 6 hspin 40 | hspin 40"); build anterior ~15.1. Um quadro de 547 ms (compilacao?).
- 3f83ea5c rodada 2: 14.62 fps em 55 s (submit 26.1, esperando o jogo 43.8, GPU 35.5 ms). Media das
  duas: ~15.2, igual a build anterior (~15.1): sem ganho mensuravel. Perfil da luta: f_0x1e3aa0 3.9%
  (era 4.3%), f_0x1e3840 2.8% (era 2.2%): as amostras nesses blocos nao eram o custo do contador/rsqrt
  em si (provavel latencia de memoria do laco). main 28.4%, brbDriver 22.3% (era 15%),
  svcArbitrateLock 9.3%, ocioso 11.9%. Quadros isolados de ~530 ms nas duas rodadas.

## Sessao 213 — brbDriver (thread de audio do jogo, BoomRangBuss)
- Luta (3f83ea5c): brbDriver 22.3% das amostras = codigo do jogo 11.5% (f_0x2a7840 2.7% = reamostrador
  polifasico: cvttps2dq por pista via double + 4 linhas de tabela + haddps), ATRAC9 4.4% (RunImdct
  1.7%, tudo em double), kernel 3.7% (svcArbitrateLock 2.2%: trava HLE nas chamadas
  sceKernelTriggerUserEvent/AddUserEvent de f_0x280ab0 e sceAjmBatch*; svcSendSyncRequest 1.4%: audout).
- Trava HLE na luta, esperada: WaitSema/SignalSema (~4000/s cada), scePthreadSetprio (3800/s, 12-19
  ms/s), sceKernelUsleep (8000/s), bsearch (1540/s, rodava o comparador do jogo sob a trava).
  "segurada pelo escalonador" 220 ms/s era erro de medida: a espera na variavel de condicao nao
  fechava/reabria a contagem (lock_released/lock_taken) -> contava o sono ocioso.
- e382826c: SetPrio/GetPrio/bsearch/qsort sem a trava (hle.c); contagem do escalonador corrigida;
  cvt(t)ps2dq de 4 pistas = xv_cvt4_f2i32 (NEON + valor indefinido 0x80000000 do x86; 33 locais) e
  haddps = vpaddq_f32 (16) tambem no promote_regs.py; IMDCT do ATRAC9 em float com vetores
  (imdct.c RunImdctF32, pares re/im separados; original em RunImdctRef; live_cmd "at9f 0|1").
  tools/at9_imdct_test.c (PC): erro max 0.13 passo de PCM 16 bits, medio 0.004; 0.2-0.4% das
  amostras arredondam diferente (1 passo). Backup do original: .backup/imdct_orig_212.c.
- e382826c luta rodada 1: 15.06 fps (62 s) = sem mudanca. brbDriver: f_0x2a7840 2.74 -> 1.98% (com mais
  audio na luta: as funcoes do ATRAC9 subiram 30-60%); RunImdctF32 2.00% (o custo esta no laco da
  janela float/double e no Clamp16, nao nas borboletas); svcArbitrateLock da brbDriver 2.17 -> 1.24%.
- main: f_0x1a5e30 5.7% + f_0x19b5d0 3.2% (parallel-for: pega itens por fetch_add e no fim GIRA em
  +0xc ate o ultimo terminar) = ~1/3 do tempo da main esperando workers. Inversao no escalonador:
  quem sai de um giro (preempt spinning) volta ao host_loop, que pega "o primeiro nao-worker" = a
  propria main -> o worker que ela espera nunca ganha aquele host.
- 933f4a43: live_cmd "sched N": 0 atual; 1 quem sai de um giro nao e escolhido de novo se outra
  thread puder rodar (Host.yield_any); 2 = 1 + rodizio sem rebaixar workers; 3 = 1 + prioridades do
  jogo (menor valor primeiro). Watchdog: "[WATCHDOG] prioridades: nome=prio(w)..." (trylock).
- Painel de progresso (claude.ai/artifact/8LcXsTg3nTo5jFV2miwJ3i) reescrito em ingles: 9 tabelas (novas:
  battle, clocks), galeria com 4 imagens dos primeiros logs (logs 1, 27, 37, 77) e 4 recentes
  (Hades 512, luta, luta com efeitos, comparacao de texturas com rotulos em ingles). Copias locais das
  imagens: scratchpad/share. bad_before.jpg ficou de fora (mostra o triangulo escuro antigo).
- A/B no jogo (933f4a43), rodada 1: A/B [sched 1]=16.79 fps (31 s) [sched 0]=14.70 fps (31 s) -> +14%.
  submit 27.0, esperando o jogo 39.2, GPU 37.0 ms. Sem defeitos relatados.
- A/B rodada 2 (jogo reaberto): [sched 1]=16.81 fps (25 s) [sched 0]=16.44 fps (24 s) -> +2%. Media das
  duas rodadas: ~+8%. Usuario: "em ambos testes o som pipocou algumas vezes" (os dois lados alternam a
  cada 6 s: sem como atribuir).
- Saida de audio: o jogo e cadenciado pelo relogio do sistema (next_deadline), o audout consome no
  relogio do audio -> a fila (6 buffers de 5.3 ms) fica onde estava no inicio (pode ser 1-2) e deriva;
  atraso > fila = vazio (estalo), fila cheia = periodo descartado.
- c1f4952f: AudioStats underruns/drops/resyncs/late_max_ns no live.txt ("audio: vazio= descartado= ressinc=
  atraso max") e por lado no abcmd ("N falhas de audio"); live_cmd "apace 1 [alvo]": porta principal
  cadenciada pela fila do audout (retorna enquanto < alvo buffers na fila, padrao 3 = 16 ms), como o
  sceAudioOutOutput do hardware; "apace 0" = antigo (padrao por enquanto).
- Repos revistos: tbittech/gow3-nx = versao de PS3 (BCUS-98111) por ps3recomp + Vulkan/NVK, ~3 fps com
  OC, na tela de brilho, "~25%"; ideias: cache do LUT de cor (temos: lattice), resolucao dinamica, cortar
  DoF/motion blur (opcoes para Hades limitado pela GPU). wie-project/PS4Recomp (GPL-2.0, macOS):
  sceAudioOutOutput bloqueia ate a fila ter espaco (ring 2 graos + 1024 quadros) = nosso apace 1;
  rsqrtps/rcpps = frsqrte/frecpe + 1 passo de Newton (precisao do x86, sem fdiv/fsqrt).
- a31bcea1 (instalada): xv_rsqrt4/xv_rcp4 (estimativa + Newton, DAZ na entrada, flush do rcp) nos 1181 +
  391 locais e no promote_regs.py; live_cmd "rcpfast 0|1" (0 = exato). f_0x1e3aa0: frsqrte/frsqrts.
  docs/switch/STATUS.md: barra de progresso (estimativa).
- a31bcea1 luta, rodada 1: A/B [sched 1]=17.59 fps (25 s, 321 falhas de audio) [sched 0]=14.40 fps (18 s,
  173 falhas) -> +22% fps; falhas/s 12.8 vs 9.6. Ao abrir (132 s com carregamentos): vazio 234,
  descartado 66, ressinc 51, atraso max 113 ms -> a fila de audio trabalha sem folga nos dois modos.
  sched 1 ficou aplicado.
- a31bcea1 (sched 1), A/B apace: [apace 1]=18.51 fps (25 s, 194 falhas de audio) [apace 0]=16.63 fps
  (18 s, 148 falhas) -> 7.8 vs 8.2 falhas/s: a cadencia nao e a causa; atraso max da thread de audio
  44-113 ms (com os 3 hosts ocupados ela espera a vez: preempcao so a cada 4096 chamadas, contador
  global). Alem disso a espera do audio (hle_thread_wait, wait_on NULL) acordava a cada sinal de
  semaforo (~4000/s).
- a1fc0cc5: hle_thread_sleep_urgent (espera em k_sleep_obj, so o prazo acorda; GuestThread.urgent;
  g_hle_urgent_tick = prazo em ticks); x64_preempt_point a cada 256 chamadas (contador por thread
  X64Ctx.preempt_tick): prazo urgente vencido -> hle_thread_preempt_urgent (trava bloqueante, cede o
  host) e o host_loop pega a thread urgente primeiro; a cada 4096 o preempt de sempre. live_cmd
  "urgent 0|1" (padrao 1). Audio: SINK_BUFFERS 10, alvo apace 4; atraso max inclui as esperas.
  sched 1 virou padrao.
- a1fc0cc5 luta: A/B [urgent 1]=16.40 fps (24 s, 287 falhas de audio) [urgent 0]=15.40 fps (18 s, 375)
  -> 12 vs 21 falhas/s (-42%), fps igual ou melhor; atraso max ainda ~110 ms. Perfil: brbDriver 21.6%
  (svcArbitrateLock 2.2%, svcSendSyncRequest 1.8%), main 22.5%, ocioso 15.1%. A prioridade so valia ao
  acordar: trabalhando, a brbDriver (~2/3 de um nucleo) era tirada do host pelo rodizio.
- ac3a5957: GuestThread.rt (quem fez espera urgente = thread de audio): preempt() nao a tira do host
  (so se ela gira); host_loop a pega primeiro quando pronta; wake_obj/wake_all de uma thread rt marcam
  g_hle_urgent_tick = 1 (vencido: o proximo ponto de preempcao entrega o host). apace 1 padrao, alvo 6
  (32 ms), consulta a cada meio periodo, desiste apos 8 periodos.
- ac3a5957, teste automatico (tools/fight_bench.py: B B no menu, Y ~7/s): ate a morte (agarrao, ~45 s):
  [urgent 1]=16.19 fps (24 s, 274 falhas) [urgent 0]=15.18 fps (18 s, 233) -> 11.4 vs 12.9 falhas/s.
  Atraso max das esperas na luta caiu para 1.5-3.5 ms (tempo real funciona), mas a fila ainda esvazia
  ~6-10x/s com alvo de 32 ms -> algo para de entregar > 32 ms, ou o contador engana.
- 32850f2f: AudioStats gap_max_ns (maior intervalo entre entregas ao audout), queued_min, low_queue (<= 1
  na fila) no live.txt. fight_bench.py: analogico esquerdo de um lado ao outro (escapa de agarroes) e
  B a cada 10 s (pulo; apos morrer, reinicia do checkpoint).
- 32850f2f automatico (90 s, sem morrer): [urgent 1]=17.24 fps (49 s, 480 falhas) [urgent 0]=16.32 fps
  (43 s, 456) -> urgent fica (+5.6%). Atraso ao acordar 0.5-5 ms, mas INTERVALO entre entregas ao audout
  55-247 ms e fila <= 1 em ~45 de 187 entregas/s: a thread de audio fica presa entre entregas.
  Suspeito: Ajm decodificando lotes na propria brbDriver (no PS4 e o ACP, em paralelo).
- bcea07f7: g_rt_wait_ns/longest/site (esperas da thread rt fora das de cadencia, com a chamada HLE em que
  estava), g_rt_lock_ns (parada na trava), g_ajm_batch_ns (tempo de decodificacao); live.txt mostra o
  pior intervalo da janela decomposto: espera / Ajm / trava / resto.
- Usuario: "depois do seu teste o FPS caiu muito, ficando a 3 fps" (32850f2f, .logs/slow3fps_32850f2f_gow3.log):
  em t=231 s de ~22 para 2-3 fps por ~100 s, "esperando o jogo" 322 ms por frame com GPU ~30 ms (CPU do
  jogo parada); comecaram streams de som novos (POS050-NAVRARMGRAB*.XVAG, luta do Poseidon). Causa
  provavel: toda thread que cadenciava QUALQUER porta de audio virava rt (nunca tirada pelo rodizio,
  pega primeiro) -> threads de som monopolizando os hosts. Prioridades do jogo (watchdog): WorkerThread0
  256 (com job), SceFios 260, snd_stream_* 270, main 281, brbDriver 306, workers ociosos 700.
- 2e946892 (instalada): espera urgente/rt so na porta principal (sink); demais portas: hle_thread_sleep
  sem urgencia (em k_sleep_obj, sem acordar por semaforo); rt mantem o host so 4 ms apos ser pego
  (RT_SLICE_NS, GuestThread.run_since); "(rt)" na lista de prioridades.
- Usuario: a queda para 3 fps foi com o Kratos PARADO apos o teste (a luta do Poseidon e 15-20 min a
  frente; POS050 sao sons do nivel).
- 2e946892 automatico: [urgent 1]=16.50 fps (49 s, 454 falhas) [urgent 0]=16.19 fps (43 s, 502) -> 9.3
  vs 11.7 falhas/s. Pior intervalo da janela 48-145 ms, quase todo "resto" (28-95 ms: a brbDriver
  RODANDO a mixagem do jogo, nao esperando; Ajm 0-8 ms; trava 0, uma vez 117 ms). Parado depois do
  teste: 20.6-21.5 fps estavel de t=204 a 306 s (sem a queda) -> correcao do rt confirmada.
- Analise do som: o processo nao tem o nucleo 3 (mascara sem bit 3: "compilacao no nucleo 2"). A
  thread de GPU (0x2B, acima dos hosts 0x2C) fica no nucleo 1 e para o host 1 por 25-35 ms a cada
  frame (submit); o watchdog tambem esta no 1; IO e profiler (0x2B) no 2; main sempre fixa no host 0.
  Os intervalos "resto" do audio = a brbDriver congelada pelo SO no host 1 enquanto a GPU grava.
- 9f916f64: live_cmd "pin <prefixo> <host|-1>" (hle_thread_pin; "fixas em host" no relatorio de
  prioridades); SINK_BUFFERS 16 e alvo apace ate 14 ("apace 1 12" = 64 ms); "afade 0|1" (padrao 1):
  fade-in de 64 quadros no periodo depois de um buraco. fight_bench.py: varios --ab em sequencia,
  cada um volta ao lado B.
- Ideia do usuario: dividir o audio entre os hosts reservando uma fatia de cada. A brbDriver e codigo
  sequencial do jogo (uma thread, nao migra enquanto congelada) -> aplicado do outro lado: cb977912
  live_cmd "gduty <trabalho_us> <pausa_us>": a thread de GPU dorme pausa_us a cada trabalho_us de
  draws (GpuDutyPoint em gow3_dk_draw), o host 1 nunca fica congelado por muito tempo. Padrao 0.
- cb977912, 3 A/B automaticos na mesma luta (90 s cada):
  [pin brbDriver 2]=16.54 fps (49 s, 192 falhas) [pin -1]=16.08 (43 s, 382) -> 3.9 vs 8.9 falhas/s (-56%)
  [gduty 2000 500]=19.03 (49 s, 210) [gduty 0]=20.31 (43 s, 302) -> 4.3 vs 7.0 (-39%), mas -6% fps
  [apace 1 12]=25.37 (49 s, 66) [apace 1 6]=24.24 (43 s, 167) -> 1.35 vs 3.9 (-65%) (fim da luta)
- 3f32fb1a: brbDriver fixa no host 2 ao ser criada; alvo apace 12 (64 ms); abcmd aceita "cmd1; cmd2" por
  lado (ab_apply); linha de comando 192.
- 3f32fb1a automatico: [pin brbDriver 2; apace 1 12]=16.94 fps (49 s, 78 falhas) [pin -1; apace 1 6]=
  15.99 fps (43 s, 458) -> 1.6 vs 10.7 falhas/s (-85%), +6% fps. Usuario no teste anterior: "alguns
  engasgos no som". Piores intervalos restantes: "trava" 36-156 ms (a thread de audio esperando a trava
  HLE: alguem a segura por >100 ms) e "resto" 103-115 ms.
- 6bf68b41 automatico (90 s): falhas de audio de volta a ~7/s -> BUG: o pin da brbDriver na criacao era
  sobrescrito por "t->pin = -1" logo depois. Maiores retencoes da trava por janela: 20-35 ms espalhadas
  por chamadas variadas (SaveData 33, AudioOutOutputs 28-58, Ajm 22-33, VideoOut 22, Usleep 23-53,
  WaitSema 26, escalonador 28; Videodec 44; eV9wAD2riIA 35-92) -> o host 1 congelado pela thread de GPU
  com a trava na mao.
- ae5dd8c8: pin corrigido (t->pin = brbDriver ? 2 : -1); "glock 1|0" (padrao 1): a cada draw a thread
  de GPU cede o nucleo 0.1 ms enquanto o host 1 segura a trava HLE (ate 1 ms por draw;
  hle_lock_held_by_host).
- Repos: AjncSystem/ShadowOfTheColossus-PC (GPL-2.0, PS4 -> Windows, x86 roda direto no PC + shadPS4/
  Vulkan): ACHADO aplicavel: S_WQM_B64 era no-op no shadPS4 (o nosso tambem): formas != "exec, exec"
  devem escrever a mascara crescida ao quad; sem isso VCC/SGPR ficava com lixo (agua lisa) e alpha test
  perdia os vizinhos do quad usados no LOD (mips errados a distancia -> suspeito do "bau parede").
  Outras ideias: flip pacer (ritmo de apresentacao), atalhos do draw thread quando nada mudou.
  LoreanXavier/pt-pc (MIT): P.T. reescrito em C++ (engine propria), nao se aplica a recomp.
- b4f57d5a (pronta, NAO instalada; release continua ae5dd8c8): S_WQM_B64 com mascara crescida ao quad
  (InverseBallot/QuadBroadcast x4/Ballot) exceto "exec, exec"; tcache_vsnp_wqm.bin (traducoes novas);
  flag sdmc:/switch/gow3/dk_no_wqm volta ao no-op; contador "S_WQM_B64 crescidas N" no log de
  compilacao. Backup: .backup/scalar_alu_before_wqm.cpp.
- ae5dd8c8 automatico: [glock 1]=16.85 fps (49 s, 30 falhas) [glock 0]=16.60 (43 s, 35) -> com o pin
  corrigido o audio caiu para 0.6-0.8 falhas/s (era ~10/s no inicio: -93%); glock fica (ajuda pouco).
  Retencoes restantes (reais): sceVideoOutSubmitFlip 16-24 ms, sceAjmBatchStartBuffer 15-22 ms,
  sceKernelStat 18-20 ms, Open/Close, sceVideodecDecode 44 ms. Causas: gow3_log_flush = fflush +
  fsdevCommitDevice (a cada 2 s) chamado com a trava; stat/fopen/fclose no SD com a trava; Ajm decodifica
  com a trava.
- 3b55fd93: gow3_log_flush de um host guest so marca o pedido (o watchdog grava e confirma a cada 3 s); 31 + 51
  fflush(g_gow3_log_file) viraram gow3_log_flush(); buffer do log 256 KB; stat/fopen/fclose do
  sceKernelOpen/Close/Stat via hle_offload (slot reservado used=2); libSceAjm inteiro sem a trava (tem
  mutex proprio). S_WQM_B64 agora opt-in (sdmc:/switch/gow3/dk_wqm).
- 3b55fd93 automatico: ~17.1 fps (era 16.6-16.85), ~1 falha de audio/s. Retencoes restantes: SubmitFlip
  15-41 ms (suspeita: com o flush adiado, o buffer de 256 KB enche e quem imprime paga a escrita no SD:
  a main imprime a cada flip) e Stat/Open 7-17 ms (resolve_ps4_path: ate 10 stat() no SD com a trava).
- 5d9be151: switch/source/log_ring.c: g_gow3_log_file = fopencookie sobre um anel de 1 MB; thread escritora
  (nucleo 1, 0x2B) grava em blocos de 64 KB a cada 0.3 s (ou com 1/8 cheio) e confirma a cada 2 s; anel
  cheio descarta (contado); crash handler drena (gow3_log_drain). gow3_log_flush = fflush (copia) +
  aviso. resolve_ps4_path com cache (4096 entradas, mutex); translate procura caminhos novos via
  hle_offload.
- 5d9be151 automatico: 17.62 / 17.21 fps (~17.4, era ~17.1), ~1.1 falha de audio/s; Stat/Open e o log
  sumiram das retencoes. Resta sceVideoOutSubmitFlip 17-26 ms por janela (o codigo do flip e curto),
  Videodec 44 ms, SaveData no carregamento. Suspeita: o preempt a cada 1024 imports (na entrada do
  import, com a trava) tira a main do host 0 no meio do SubmitFlip.
- 34b0cce9: live_cmd "mainkeep 1|0" (padrao 0): preempt() nao tira a main (s_main_thread) do host nos turnos;
  ela cede ao esperar ou girar.
- 34b0cce9 automatico: [mainkeep 1]=19.20 fps (49 s, 13 falhas) [mainkeep 0]=18.21 fps (43 s, 4) -> +5.4%
  (ate 60 s, parte pesada: 18.98 vs 16.98 = +12%); audio ~0.2 falha/s. SubmitFlip ainda 17-24 ms em
  algumas janelas mesmo com mainkeep -> outra causa (suspeita: o flip acorda a thread de GPU, que toma o
  nucleo 1 de quem chamou se estiver no host 1, com a trava).
- 9f38ad0c: mainkeep 1 padrao; gow3_dk_gpu_lock_yield tambem antes de cada item da fila da GPU; log
  "[GPU] sceVideoOutSubmitFlip pela thread X no host N" (3 primeiros).
- Log: sceVideoOutSubmitFlip vem da eop_thread (prio 700), ora no host 0, ora no 1; glock 1 vs 0 sem
  diferenca (17.57 vs 17.56) -> a retencao de ~20 ms do flip nao e a thread de GPU; 1 por janela: adiado.
- Teste S_WQM_B64 (dk_wqm no SD, cache novo tcache_vsnp_wqm.bin): "S_WQM_B64 crescidas 0" apos ~5 min
  (inicio do jogo): os shaders do GOW3 nao usam a forma != "exec, exec" (o bau nao vem dai). O cache
  novo forcou retraduzir tudo e ~85 programas foram para o UAM (114 mil draws esperando programa em 300
  frames, Kratos branco, geometria faltando): o tradutor atual gera modulos diferentes dos do pacote ->
  as traducoes em tcache_vsnp.bin sao de builds antigas (mudancas de GLSL sem subir TCacheVersion nao
  chegam aos programas em cache). Marcador apagado (sys-botbase "fileDelete" funciona).
- Perfil da luta (9f38ad0c, 17.9 fps): svcArbitrateLock 2.6% (era 8-9%), f_0x1a5e30 2.5% (era 5.7%),
  WorkerThread0 19.5% / 1 14.8% (mais trabalho util); quentes: f_0x214ef0 9.2%, f_0x1e3aa0 6.8%,
  x64_dispatch 6.4%, f_0x1e3840 4.9%, f_0x1fbbc0 2.9%, f_0x1fcf30 2.9%.
- x64_dispatch: o caminho rapido escrevia em 3 globais a cada chamada de toda thread (++s_dispatch_count,
  g_last_rva_history[g_last_rva_idx++]) -> linha de cache pulando entre nucleos. Imports: g_import_calls[i]++
  e s_import_tick globais.
- b4966200: X64Ctx.rva_idx/rva_hist[32] por thread (x64_rva_hist(i) = da thread atual ou da main no
  watchdog; crash handler mostra a da thread que caiu); g_x64_progress (a cada 256 chamadas) para o
  watchdog; caminho rapido sem contador global; g_import_calls amostrado (1/8); preempcao de imports
  pelo ctx->preempt_tick.
- b4966200 automatico: 18.25 / 18.00 fps (~18.1), audio 15 falhas em 92 s; x64_dispatch 6.4% -> 5.1%.
- 8c17162c: scripts/direct_calls.py (idempotente; reaplicar apos regenerar o codigo): 23258 chamadas
  x64_dispatch(ctx, 0x<rva>ULL) para funcoes do jogo (fora dos stubs de import e dos modulos libc/Fios)
  viraram X64_CALL_DIRECT(ctx, rva, f_0x<rva>) (x64ctx.h: ctx->rip, historico da thread, tick de
  preempcao, chamada direta); game_funcs.h com as 8642 declaracoes. Tabela de despacho sem substitutos
  (nenhuma entrada != f_0x<rva>). Restam 8345 chamadas por dispatch (indiretas, imports, modulos).
- 8c17162c automatico: 19.86 / 18.98 fps (~19.4, era ~18.1: +7%), audio 0.6 falha/s; x64_dispatch saiu
  do topo (era 5.1%). Perfil: f_0x214ef0 9.6%, f_0x1e3aa0 6.4%, f_0x1e3840 5.1%, f_0x1fcf30 3.1%,
  f_0x1fbbc0 2.9%, f_0x1a5e30 2.5%, svcArbitrateLock 1.8%; main 19.8%, brbDriver 19.0%, WT0 19.0%,
  WT1 14.7%; ocioso 11.4%.
- 8c17162c, blocos quentes dos workers (janelas da luta): f_0x214ef0 e f_0x1fcf30 com vetores no contexto
  (X64Vec + memset/memcpy em xv_load: 22% das amostras da f_0x214ef0); f_0x1e3840 68% num laco
  (0x1e39e6); f_0x1fbbc0 30% em leituras de 16 bytes; f_0x1e3aa0 espalhado.
- Causa: convert_vectors e tudo-ou-nada e fits_128 recusava a funcao inteira por 3 usos de 256 bits:
  "vxorps ymm, ymm, ymm" (zerar) + 2 "vmovups [rsp+x], ymm" (limpar 64 bytes da pilha). 199 funcoes no
  contexto (180 por 256 bits).
- promote_regs.py narrow_zero256: o xor de 256 bits de um registrador consigo mesmo vira 128 bits e a
  gravacao de 32 bytes de um registrador com a metade de cima zerada (desde esse xor, sem chamada nem
  alvo de salto no meio) vira 16 bytes + xv_st_zero16 (x64simd.h). Pipeline confirmado: promover
  out/game_orig/game_020/021.c reproduz os arquivos instalados (0 diferencas, desfazendo as chamadas
  diretas). Regenerados 020 e 021 (+ direct_calls.py): 12 funcoes passaram para vetores em registrador.
- de55f650: f_0x214ef0 108 KB -> 72 KB de codigo, sem memset; f_0x1fcf30 29 -> 37 KB (32 chamadas: salvar
  e recarregar os vetores em cada uma). Backup dos arquivos anteriores: .backup/before_zero256/.
- de55f650 automatico: 21.25 / 21.40 fps (~21.3, era ~19.4: +10%); audio 15 falhas em 92 s.
- Pipeline do codigo do jogo (confirmado: reproduz os 35 arquivos): out/game_orig -> scripts/game_patches.py
  -> scripts/promote_regs.py -> scripts/game_hooks.py -> scripts/direct_calls.py. Regenerados todos com
  narrow_zero256: vetores 7836 funcoes convertidas, 43 no contexto (eram 199); 124 funcoes mudaram, todas
  pelo padrao de 256 bits. Backup: .backup/before_regen_all/.
- dbc66f30: build com tudo regenerado.
- dbc66f30 automatico: 20.65 / 21.10 fps (~20.9, igual a de55f650 dentro da variacao), audio 4 falhas em
  92 s. Perfil: main 24% (f_0x1a5e30 4.7% = ~20% do tempo da main esperando workers); f_0x1e3aa0 6.8%,
  f_0x1e3840 5.3% (64% num laco = resolvedor de restricoes de distancia: delta, rsqrt, rcp, correcao das
  posicoes; traducao ja boa, custo e a fisica), f_0x214ef0 3.8%, f_0x1fbbc0 3.5% (25% em leituras de 16
  bytes). brbDriver 19.1% = mixagem do jogo 10.1%, ATRAC9 5.4%, kernel 2.2% (svcSendSyncRequest 1.7%:
  IPC com o audout, varias consultas GetReleased por periodo).
- c78e3cbd: apace estima a fila pelo relogio (s_sink_mark_queued/ns gravados a cada entrega; uma consulta
  ao audout por entrega em vez de varias); PcmFloatToShort do LibAtrac9 em NEON (floor(x+0.5) com
  vcvtmq + vqmovn = Clamp16(Round(x))) para 1 e 2 canais.
- c78e3cbd automatico: lado A 22.31 fps (49 s), ~21-22 no geral; audio 6 falhas em 90 s; Clamp16 saiu do
  perfil (PCM em NEON); svcSendSyncRequest da brbDriver igual (1.71%): o IPC nao vinha das consultas a
  fila. brbDriver 18.9%, main 24.5%, WT0 17.9%, WT1 13.4%.
- Luta inicial no dia: ~15.1 -> ~21-22 fps (+40%); audio ~10 -> <0.2 falha/s.

## Sessao 215 — Hades (c78e3cbd)
- Vista de Hades: ~12 fps, GPU 80.4 ms/frame (submit 44.3, present 36.6, esperando o jogo 0.6 ms); passada
  principal 59.1 ms com 1212 draws, pre-passada 7.6 ms (antes: fe790bb4 13.6-14.5 fps, GPU ~70, principal
  ~51 ms; posicao da camera pode diferir). A/B glock 0 vs 1: 12.00 vs 11.98 fps -> glock nao e a causa
  (deixado em 0).
- Por tipo de draw: EQUAL sobre a pre-passada 38.2 ms em 561 draws, dos quais 325 SEM AMOSTRA custam 18.6 ms
  (vertices sem pixel: a oclusao condicional cobre so parte). Um draw do programa 259 (2355 vertices, 22
  amostras) leva 6.2 ms: espera embutida (barreira/copia) atribuida a ele. Programa 50 (PS 226 regs) 3.3 ms
  em 1 draw (tela 512x320).
- Oclusao (gow3_dk_draw): pre-passada mede amostras por chave (index_addr, count, vertex_offset, instances,
  instance_offset); principal EQUAL condiciona so a primeira vez por chave; chave repetida em escrita de
  profundidade (ex.: mapa de sombras) vira ambigua; o frame capturado (g_draw_stamps) roda SEM oclusao, entao
  "325 draws sem amostra 18.6 ms" superestima (nos frames normais ~195 sao pulados).
- 8a4c0da7: contadores por frame dos EQUAL nao condicionados (sem medida / ambiguos / repetidos);
  live_cmd "occlkey 0|1" (alvo de profundidade na chave, padrao 1) e "occlrep 0|1" (repetidos condicionados
  no mesmo relatorio, padrao 1).
- 8a4c0da7 na vista: A/B [occlkey 1; occlrep 1]=12.93 [0;0]=12.83 fps (+0.8%); contadores: EQUAL 1133 por
  frame, 525 condicionados, 327 pulados, sem medida 0, AMBIGUOS 608 (malhas iguais em lugares diferentes),
  repetidos 0. Os draws escondidos custam pouco.
- A/B GPU na vista ("abscope 1" = so a passada principal EQUAL): PS branco 16.66 vs 13.46 fps; VS e PS nulos
  16.84 vs 13.11; SEM os draws 17.00 vs 13.07. -> a passada principal inteira custa ~18 ms do quadro (PS ~14,
  VS ~3); sem ela o quadro fica em ~59 ms: o limite seguinte e a CPU da thread de GPU gravando (~44 ms,
  ~37 us por draw para ~2400 draws: vertices 8.1, programa 7.6, texturas 6.5, buffers 5.3, chamada 2.1 ms;
  subfases ProgramSpec 5.0, BindVertexInputs 6.1, BindTextures 4.6, BindStageBuffers 4.2, CachedRangeFor
  3.4, RefreshFlatBuf 2.1). O "GPU 80 ms" inclui a GPU esperando comandos.
- eb09bf35 na vista: ~2520 draws por frame; mesmo programa que o draw anterior 82%, mesmos dados de
  usuario VS 61%, PS 75%, ambos 61%.
- 6f3319b1: live_cmd "drawfast 0|1" (padrao 0): com o mesmo programa, os mesmos dados de usuario dos dois
  estagios, o mesmo viewport/escala e a mesma g_bind_epoch (sobe em BeginFrame, KickPartial, Dispatch,
  present e troca de alvos), o draw pula BindStageBuffers + push UBO e BindTextures (o bloco de draw so e
  refeito se a instancia base mudou) e so religa os vertices se precisar de mais vertices/instancias. Linha
  "estado repetido" agora tambem no live.txt, com rapidos/religados por frame.
- 6f3319b1: MENU PRETO (so o logo) mesmo com drawfast 0: o laco das texturas passou a usar o ponteiro
  `scales` (last_scales) e o memcpy do bloco de draw ficou com sizeof(scales) = 8 bytes -> escalas de
  textura zeradas. 528189bd: sizeof(last_scales[which]).
- 528189bd na vista: A/B [drawfast 1]=12.45 [drawfast 0]=12.05 fps (+3.3%), submit ~41 ms (era ~45); captura
  com drawfast certa. ~786 rapidos por frame em media (metade do tempo ligado), TODOS religaram vertices
  (cada parte da malha alcanca mais longe no mesmo buffer).
- 30c6035a: no caminho rapido, quando precisa religar, liga o buffer de vertices inteiro (tamanho do V#,
  limitado a MaxVertexBytes) uma vez por sequencia.
- 30c6035a na vista: A/B [drawfast 1]=12.54 [drawfast 0]=12.11 fps (+3.6%); religados 786 -> 189 por frame;
  submit 39.4 ms; captura certa. drawfast 1 aplicado.
- Encadeamento (linha do tempo): 2 frames em voo (EndFrame envia N e espera a cerca de N-1). Gravacao
  termina em ~36 ms, a CPU espera ate ~78 ms: a GPU de fato ocupada ~78 ms -> GPU limita. Os carimbos por
  passada sao gravados quando o processador de comandos chega neles (enganam: "principal 59 ms").
- A/B: sem os draws fora da passada principal 18.47 vs 12.69 fps; PS branco fora dela 14.52 vs 12.69; SEM
  NENHUM draw 19.57 vs 12.99 (~51 ms: GPU quase ociosa, gravacao ~46 ms e "esperando o jogo" 6.7 ms).
  Limites em Hades: GPU ~78 ms (draws: PS ~24 ms = principal 14 + resto 10, VS ~3, mais o que fica
  escondido atras do piso), gravacao da thread de GPU ~36-46 ms, CPU do jogo ~45-50 ms (como a luta).
- Analise estatica dos 17017 modulos locais (out/shadercache, 17/11): pixel mediana 39 registradores (p90 52),
  17 com derrame (255 regs, scratch 4608), codigo mediana 5.4 KB; vertice mediana 44. out/uamtest_shaders e
  de 26/10 (tradutor antigo). Para o GLSL atual dos programas caros de Hades: bb2f6949 com o marcador
  sdmc:/switch/gow3/dk_tcache_fresh -> cache de traducao novo tcache_r2.bin (o antigo fica intacto); os
  programas traduzidos na sessao tem GLSL e os 8 mais caros sao gravados em sdmc:/switch/gow3/glsl/top_p*.

## Sessao 216 — corrida do pacote de draw: o jogo 2-3 frames a frente da thread de GPU
- Cache novo (dk_tcache_fresh) no menu: ombreira preta numa abertura, Kratos preto noutra; com o
  cache antigo tudo certo; reaberto com o tcache_r2 gravado: tudo aparece (demorou ~30 s) -> nao e
  traducao ruim gravada, e a leitura em tempo de execucao.
- ed636804 (sonda): menu = 2 envios por frame. ValidateVariant por atraso do jogo (envios na fila
  depois do processado): conferidas 0/~6000/~9000 (atraso 0/1/2+), corrigidas 0/5-8/5-17 por 300
  frames. "jogo enviou 9902, thread de GPU no 9898 (atraso 4); envio na fila ha 44-58 ms; espera
  0x..28 != 0 liberada com 1, agora 2". A thread de GPU fica ~2 frames atras; o jogo ja escreve o
  pacote do frame N+2 (buffer duplo) enquanto lemos o N: leitura TARDE (nao cedo, como se achava
  em 196; por isso o "defer" nao ajudou).
- ae548f9c: "throttle N" (live_cmd): no envio, o jogo espera (ate 40 ms, trocado para fora) enquanto ha N
  ou mais envios dele nao processados. Linha "[GPU TEMPO] jogo contido no envio". Padrao 0.
- ae548f9c no menu (por live_cmd, ~30 s cada): throttle 0: corrigidas 14-107/300 frames, fila 48-62 ms;
  throttle 2: 10-39, fila 31-37 ms; throttle 1: 5-53, fila 26-37 ms; fps 59.4-59.6 em todos; esperas
  ~3.5 ms/frame, 0-1 esgotadas. Atraso nas conferencias sempre 1 com throttle (o 2o envio do frame
  na fila). Conter o jogo NAO tira as correcoes: nao e o frame N+2 sobrescrevendo.
- 1f81eb34: na correcao, as palavras do walk que mudaram entre a leitura do GetProgram e a releitura:
  indice, endereco de origem (SrtWalkerTrace), regiao/tipo de memoria, antes -> depois, 3a leitura.
- 787ff27b ("vardiag N"): 40 de 40 correcoes SEM nenhuma palavra do walk mudada (sempre prog 13 <-> 14,
  em rajadas num frame). Causa real: o memo do ProgramSpec (log 186) e chaveado pelas palavras
  achatadas, mas os V# do fetch shader sao lidos direto da memoria por ponteiro de user data
  (VertexAttribute::GetSharp -> ReadUdReg), fora das palavras: dois objetos com o pacote no mesmo
  endereco (frames diferentes) davam a mesma chave e o memo devolvia a variante do outro. NAO e
  corrida com o jogo (a hipotese das sessoes 196-198 estava errada; ValidateVariant so remendava).
  Com cache novo a variante certa nem chega a ser pedida (GetProgram sempre ve a errada) e o
  ValidateVariant pula o draw -> ombreira/Kratos pretos ate reiniciar.
- 331fe540: chave do memo inclui a dword 3 (formato/dst_sel) e o step rate de cada V# do fetch; memo
  limpo quando um Info e criado (g_gow3_info_epoch: chave usa enderecos de Info, reutilizaveis).
- 331fe540 com cache novo (tcache_r2 apagado): Kratos e ombreira CERTOS na 1a abertura; corrigidas 0
  por 300 frames (antes 10-107). Conferidas subiram para ~306/frame (mais familias com variantes).
  varcheck 0 vs 1 no menu: fase "programa" 2.1 vs 3.6 ms/frame; submit igual (menu espera o jogo).
- a875cbe1: varcheck padrao 2 (1 draw em 32; "varcheck 0|1|2"), vardiag padrao 0 (a copia das palavras
  rodava em toda conferencia enquanto restavam relatorios).
- a875cbe1 em Hades com cache novo: fila do UAM parada em ~75 por minutos (compilacao a 0x2E, abaixo
  dos hosts 0x2C: cena presa na CPU nao deixa tempo). "cprio 43" ao vivo: 79 -> 61 em 2 min, jogo a
  17-22 fps com engasgos de 0.7-1.3 s (cada UAM). "variantes refeitas" 79 -> 167 em 3 min: a traducao
  assincrona le os descritores depois do draw (slot do pacote ja de outro objeto) e o refazer so
  acontecia depois do UAM (~1 s jogado fora cada).
- 8bb6514c: (1) variantes traduzidas com a COPIA dos descritores do draw: a thread de GPU guarda as palavras
  do walk do primeiro programa da familia (feito neste draw) e os V# do fetch; o tradutor usa por
  thread_local (Shader::gow3_flat_override em Info::RefreshFlatBuf, Shader::Gcn::gow3_fetch_override
  em VertexAttribute::GetSharp), so com tamanho e user data iguais; 2a tentativa sem copia
  ("varsnap 0|1"). (2) variante que sai com outra spec nao vai ao UAM (refeita direto). (3) "cboost":
  com programas pendentes ha 2 s, traducao e UAM sobem a 0x2B; voltam a cprio com a fila vazia.
  Linha compilacao: "variantes com a copia dos descritores N (M ainda diferentes), UAM poupado K".
- 8bb6514c em Hades (cache novo pela metade): pico 177 pendentes; zerou em ~7 min com o cboost (6-12
  fps e engasgos ate 2 s enquanto isso). 232 variantes com a copia (44 ainda diferentes = 19%), 70
  UAM poupados. Depois 12.5 fps.
- Frame capturado (auto a cada 600 frames, carimbos sem barreira): GPU por programa: prog 13 (pre-
  passada, VS 8/PS 4 regs) 10.0 ms em 908 draws; 14 (VS 52) 2.7 ms/218; 413 (VS 16) 2.6 ms/125 ->
  pre-passada ~15 ms; principal 517 5.5 ms/112, 415 4.7/73, 423 3.3/54, 533 2.7/44, 520 2.7/29 ...;
  prog 50 (PS 226 regs, 512x320) 3.2 ms num draw. Passada: alvo principal 56.4 ms/1200 draws; alvo
  720x432 fmt 43 5.9-6.7 ms/1200 draws.
- top_p*.glsl nao gravados: programas do cache nao guardam GLSL. 96165ae9: "glsl N [N...]" retraduz o
  programa no proximo draw dele (na thread de GPU) e grava glsl/top_p<N>_<estagio>.glsl.
- 96165ae9 em Hades: GLSL de 50/13/14/311/254/316/309/270/249/252 baixado (scratchpad, nao distribuir).
  Prog 50 = desfoque 5x5 com decodificacao sRGB manual por amostra (75 pow, 25 texturas; 226 regs).
  Main PS: ~17 multiplicacoes legadas (a==0||b==0?0:a*b) por shader, 5 delas quadrados.
  Pre-passada 13: VS 8 regs/PS vazio; carimbos sem barreira inflam desenhos depois de trocas (7 ms
  num draw de 687 vertices). "ab 3" (sem draws) 37 ms = GPU esperando a gravacao (envios parciais),
  nao trabalho. EQUAL: 640 de ~1400 draws sem amostra; oclusao: 253 EQUAL/frame "ambiguos" (malha
  com copias na pre-passada) nunca condicionados.
- 21903764: "abprog N..." (A/B so nesses programas); "occlgroup 0|1" (padrao 1): por chave um par de
  relatorios (inicio antes da 1a copia, fim regravado apos cada copia) -> ambiguos condicionados,
  conservador (o intervalo inclui o que foi desenhado no meio).
- A/B por programa (abprog 50) na vista: sem os draws do 50 12.43 vs 12.23 fps; PS branco 12.59 vs
  12.01 -> desfoque custa ~1-3 ms (carimbos diziam 6.5). occlgroup 1 vs 0: 12.0 vs 12.1 (stat de
  "pulados" no fim do frame engana no modo grupo: copias depois movem o par).
- e2e8624e: "occlwait" (barreira cheia na transicao pre-passada -> draw condicionado; o 0x554 e lido
  pelo front end, que corre a frente: relatorios ainda nao escritos -> desenha). 0.8 esperas/frame;
  occlwait 1 vs 0: 11.97 vs 12.07; com occlgroup 1 vs 0: 11.99 vs 12.03. Sem ganho: pular EQUAL
  invisiveis nao limita Hades. ddebef6d: occlgroup e occlwait padrao 0.

### Sessao 217: medicao exata em Hades (dk_gpu_prof)
- Com `dk_gpu_prof` (barreira antes de cada carimbo) a captura automatica em Hades nao saiu nos frames 5400-7200 e no 7800 o jogo caiu: `{FATAL} deko3d error (1) in dkQueueFlush - gpu channel kickoff failed`, dentro de um envio parcial do frame carimbado.
- Causa provavel: `DkBarrier_Full` tambem desliga a pre-busca da lista (uma divisao da lista por barreira); ~2500 por frame em Hades estouram o envio. Fora de Hades (~650 draws, frame 4800) a captura saiu.
- A160 (`58da9db5`): a barreira do carimbo passa a `DkBarrier_Primitives` (espera ociosa, sem dividir a lista); o fim do frame continua com Full. Diagnostico novo no live: "frame capturado pedido", "frame capturado enviado" (carimbos, KB de comandos), "falha no frame capturado" (carimbos de inicio/fim, resultado da espera) e "falha: memoria de comandos do frame esgotada".
- A160 com Primitives: sem queda; "frame capturado pedido: frame 6001" mas nada enviado -> o frame pedido nao teve draws.
- Achado: em Hades os presents saem EM PARES. FPS: em 10 s, 60 frames acima de 100 ms e 60 abaixo de 50 ms; "GPU" da linha FPS (~165 ms) = 2x a media A/B (~83 ms, que mistura frames de ~5000 draws com frames vazios). Causa: o flip vem da eop_thread depois que nossa thread de GPU grava o EOP do frame A; o envio do frame B ja esta na fila na frente -> A e B gravados seguidos, flips A e B juntos. Na tela, ~6 imagens distintas por segundo (pares), embora o jogo faca ~12. A captura automatica (frame par) caia sempre no vazio.
- A161 (`64a871b0`): gpu_present da eop_thread entra na fila depois do ultimo present e antes dos envios ainda nao iniciados (`flipfirst 1`, padrao; live "flipfirst 0|1"); contadores na linha "sincronia agora" (flips adiantados, envios pulados). Captura automatica tenta o frame seguinte (ate 4) se o pedido sair sem draws.
- A161 em Hades: pares sumiram (10 s: 136 frames acima de 50 ms, so 2 acima de 100 ms); A/B [flipfirst 1]=13.84 fps vs [flipfirst 0]=11.90 fps (+16%); GPU 73 ms/frame (era ~83 com pares). Captura com Primitives saiu (frame 4801, 2065 carimbos, 1792 KB de comandos).
- Captura exata (com barreira por draw, sem oclusao, 116.8 ms): EQUAL sobre a pre-passada 98.4 ms em 1300 draws / 1.42 M vertices / so 301 mil amostras; 435 draws sem amostra custaram 28.5 ms. Pre-passada (escrevendo profundidade) 4.3 ms em 622 draws / 694 mil vertices. Ex.: prog 290 com 777 vertices e 0 amostras = 676 us; prog 329 com 297 vertices e 0 amostras = 581 us -> custo no VS, nao no PS.
- VS dos programas de cena acesa (435, 290...): 5 lacos de iluminacao por vertice (contagens em buf86.data[9].x, [10].x, [11].x; luzes em buf87, 48 bytes cada), todos sob a trava `gow3_loops > 4096`. Os PS 290/329 nao tem discard nem efeitos colaterais. Suspeita: contagens enormes/erradas -> lacos ate a trava (luzes fora do buffer contribuem 0, a imagem fica certa).
- A162 (`47b3584b`): live "ubodiag N K" registra as 64 primeiras palavras de cada buffer do programa N em K draws (linhas "GLSL do programa N: buffer vsI ...").

### Sessao 218: A162 em Hades — o VS nao e o gargalo; o piso e a gravacao
- ubodiag 432 (programa aceso mais caro nesta sessao): buf86 data[9..11] = (8,19,23,..), (19,23,..), (23,..);
  buf87 = 1104 bytes = 23 luzes x 48. Laços 0..8, 8..19, 0..8, 8..19, 19..23 = 42 voltas por vertice, legitimas
  (nenhum perto da trava 4096). Hipotese da sessao 217 descartada. uam offline: VS 432 = 6.3 KB de codigo.
- A captura com espera por draw mede LATENCIA (VS -> raster -> PS de um draw isolado), nao vazao: draws sem
  amostra "custam" o mesmo que os visiveis por isso. Nao usar o custo por draw da captura para decidir.
- A/B (abcmd 6, flipfirst 1, dk_gpu_prof ligado): sem draws EQUAL 16.06 vs 14.29 fps; sem os outros 16.17 vs
  14.19; sem NENHUM 16.48 vs 14.25. Tirar qualquer metade ja leva ao piso de ~61 ms.
- Linha do tempo: modo 0 grava o frame ate ~49-54 ms e espera a GPU (frame anterior) ate ~66-72 ms; modo 3
  (sem draws) grava ate ~55-60 ms e nao espera. GPU ocupada ~70 ms vs gravacao ~50-57 ms: GPU limita por
  ~15 ms, logo atras vem a gravacao da thread de GPU (~20 us/draw x ~2500).
- abscope 1 estatico: PS branco -> passada principal 32 ms (era 41), 15.8 fps; VS nulo + PS branco -> 30 ms,
  16.2 fps. A passada principal nunca fica abaixo do tempo de gravar os ~1200 draws dela (GPU alimentada aos
  poucos, envio a cada 200 draws): o trabalho real dela na GPU e ~10 ms acima disso.
- drawfast 1 vs 0 agora: 13.76 vs 13.73 fps (sem efeito com flipfirst; a GPU limita).
- GPU TEMPO: submit ~40-48 ms; fases programa ~10, texturas ~8-11, vertices ~8-10, buffers ~6-7, chamada ~3;
  subfases ProgramSpec 7.5, BindTextures 8.5, BindVertexInputs 7.5, BindStageBuffers 6.1, RefreshFlatBuf 3.7.
- Conclusao: ganho so de GPU em Hades tem teto ~+13-15% (16-16.5 fps) ate a gravacao cair; para passar disso
  e preciso cortar a gravacao (~50 ms/frame) E ~15-20 ms de GPU.
- Usuario: no inicio do jogo esperou muito carregando shaders ("SH") — investigar (tcache / dk_tcache_fresh).
- A163 (`4394adc2`): linha "[NUCLEOS]" a cada 10 s (log + live): % ocupado de cada nucleo (IdleTickCount lido por
  uma thread 0x24 em cada nucleo, a cada 100 ms) e % de um nucleo por thread nossa (ThreadTickCount: hosts
  h0..h2, gpu, traducao, compilacao, perfil, watchdog) + resto; a linha "[PERFIL]" (threads guest) tambem no live.
- A163 na vista (14 fps): n0 88-95% (h0 90-98%), n1 93-95% (gpu 71-78% + h1 15-22%), n2 64-75% (h2 61-69%),
  resto ~1%. PERFIL: ocioso 41% das amostras, main 16% (~35 ms/frame), brbDriver 8%, Workers ~24%: o h0 queima
  o nucleo 0 girando ocioso (s_idle_spin_us) mais que rodando o jogo. Thread de GPU ~51 ms de CPU/frame.
- flush 0 (GPU recebe o frame inteiro: carimbos sem fome) + abscope 1, GPU por frame: modo 0 74 ms; PS branco
  42; VS nulo + PS branco 20; sem draws EQUAL 20. => passada EQUAL = 54 ms: PS ~32, VS+raster ~22 (bate com a
  conta de ALU dos 42 lacos de luz por vertice x 1.35 M vertices). O resto do frame inteiro = 20 ms.
- PS 432: ~100 instrucoes TGSI, 3.7 KB, 5 texturas: em ~0.3-1 M pixels seria < 1 ms. 32 ms => o PS roda em
  muito mais fragmentos (z tardio?). A variante early so vale com stencil do jogo desligado, mas nao testamos
  stencil (stencilTestEnable sempre 0).
- A164 (`e89af346`): linha "early-Z no EQUAL" (draws com a variante / sem variante / sem por stencil do jogo /
  outros) e live "earlystencil 0|1" (variante early mesmo com stencil do jogo ligado).
- A164 na vista: early-Z no EQUAL: 885 draws/frame, TODOS com a variante early (0 por stencil). Hipotese
  descartada. PS 432 le 27 dos 32 componentes dos 8 atributos. Descritores invalidados so 1x por frame.
  Captura serializada: EQUAL 96 ms vs 54 ms em fluxo (pouca sobreposicao entre draws).
- A165 (`3bdfa278`): live "eqlights 0|1" (experimento): zera as contagens de luzes (palavras 36/40/44 do bloco
  do VS reconhecido pelo padrao deslocado) na copia enviada -> nenhum laco de luz roda; contagem na linha
  "early-Z no EQUAL".
- A165 na vista: flush 0, GPU por frame eqlights 1 = 26 ms vs eqlights 0 = 73.5 ms -> OS LACOS DE LUZ POR
  VERTICE CUSTAM ~47 ms dos 73 de GPU (785 blocos zerados por frame). A/B fps (flush 200): [eqlights 1]=16.16
  vs [eqlights 0]=14.13 (sem eles bate no piso da gravacao ~61 ms).
- VS 432: caminho de skinning com pesos constantes (osso 1, peso 1 -> objeto rigido; matriz de vs0/buf75) e
  posicao no mundo (_853,_840,_831) vinda de attr0. Lacos 1 e 3 (luzes 0..8) e 2 e 4 (8..19) recalculam a mesma
  atenuacao (sqrt + cos) por luz; so muda o produto com outra normal/acumulador. Atenuacao: luz.w = 1/alcance,
  clamp(w*dist) = 1 -> (1+cos(pi))^2/4 = 0 exato: luz fora do alcance soma +0.0.
- Luzes (buf87): alcances 10-65 unidades (w 0.015-0.1).
- Plano A (luzes por objeto). Os 5 lacos multiplicam o termo da luz por (1+cos(pi*clamp(w*dist)))^2/4 (laco 2:
  tambem 1/max(0.001,dist), finito): zero com w*dist >= 1 e w > 0 (w <= 0: alcance infinito, nunca cortar).
  Posicao no mundo no caminho rigido (bloco palavra 52 = data[13].x == 0): colunas data[0..2] x attr0.xyz + data[3].
- A166 (`05fe5c8f`, so mede): por draw com o bloco de luzes, caixa de attr0 nos vertices [base_vertex,
  base_vertex + max_indice] (cache por faixa/passo/formato, calculada uma vez), levada ao mundo (centro + |M| x
  meia-extensao, folga 1e-4 rel + 1e-3), luz mantida se dist(luz, caixa) * w < 1.002; linha "luzes por objeto":
  luzes por draw e voltas por vertice (ponderadas pelas invocacoes) antes -> depois; live "lcmeasure 0|1".
- A166 na vista: 1245 draws/frame com o bloco de luzes: rigidos 890, com esqueleto (data[13].x != 0) 355, sem
  caixa 0. Luzes por draw 20.8 -> 12.2 (so rigidos: ~20.8 -> ~8.8); voltas por vertice (ponderadas, 1.36 M
  vertices/frame) 38.2 -> 21.9 (-43%) => ~-20 ms de GPU estimados (dos ~47 dos lacos). submit subiu ~3-5 ms
  com a medida ligada (vertices 13.6 ms vs 8-11).
- Outra cena (41 fps): 197 draws com o bloco, voltas 26.2 -> 19.1 (-27%).
- Programa 286: seletor rigido/esqueleto em data[12].x (432: data[13].x) -> a separacao "com esqueleto" da A166
  (palavra 52 para todos) nao vale; a A167 usa a palavra verificada por programa.
- switch/gpulib/shim/gow3_lightcull.h: CheckShader(GLSL do VS): bloco B das contagens (so data[9].x x4,
  data[10].x x3, data[11].x x1; toda leitura de B por indice constante), 5 lacos com guarda 9/10/9/10/11,
  corpos canonicos (variaveis renumeradas, B/L renomeados, FNV) na lista de 432 (286 da os mesmos 5 hashes),
  luzes L lidas so dentro dos lacos, B e L blocos uniformes, posicao no mundo subtraida nos 5 lacos avaliada
  simbolicamente = data[0..3].c x attr0.xyz,1 no ramo do seletor (B.data[K].x != 0u, K por programa).
  tools/lightcull_check.cpp (PC): 432 e 286 aceitos; recusa coeficiente trocado, luz lida fora do laco,
  constante mudada no laco, contagem lida a mais.
- A167 (`79ed1d17`): "lightcull 0|1" (padrao 1; sdmc dk_no_lightcull desliga). Programa com bloco de luzes ->
  VS retraduzido na thread de traducao (depois das traducoes reais, um por vez) e checado; aceito se mesma
  especializacao. Draw rigido de programa aceito: caixa de attr0 (cache por faixa + amostra de 8 vertices),
  luzes alcancaveis (dist*w < 1.002, folga na caixa) copiadas em ordem para o inicio de uma copia do buffer de
  luzes, contagens novas numa copia do bloco (palavras 36-38/40-41/44), as duas religadas (Upload direto);
  drawfast desligado nesses programas. Linhas "luzes por objeto: programa N aceito/recusado" e resumo a cada
  300 frames.
- A167 na vista: so 1 programa aceito em 7 min ("nao verificados" 1225 de 1237 draws): o resultado da
  verificacao so era recolhido num draw do proprio programa; o primeiro verificado nao voltou a ser desenhado
  e a vaga (uma verificacao por vez) ficou presa.
- A168 (`32b67099`): g_lc_pending (programas nunca sao liberados): resultado recolhido em qualquer draw.
- A168 na vista: 14 aceitos, 272 recusados "sem laco de luzes". O GLSL dos recusados 395/449 baixado pelo
  "glsl N" (traduzido na thread de GPU, no draw) passa no verificador do PC com os mesmos 5 hashes: a
  retraducao na thread de traducao lia os descritores do pacote ja reescrito pelo jogo (outro objeto) e saia
  especializada sem os lacos.
- A169 (`0d6a1ef4`): a verificacao leva a copia dos descritores do draw (flat dos dois estagios + V# do fetch
  do proprio programa, frescos apos BindStageBuffers) com SnapshotScope; especializacao diferente -> nova
  tentativa (ate 4, 30 frames depois) antes de julgar.
- A169 na vista (apos ~2 min): 279 programas aceitos, 1 recusado; 1233 draws com o bloco/frame: 958 cortados,
  147 com esqueleto; luzes por draw 20.9 -> 10.2; voltas por vertice 38.3 -> 17.6 (-54%).
- flush 0: GPU por frame lightcull 1 = 54 ms vs lightcull 0 = 90 ms (-40%; nesta posicao da vista o normal
  estava em 90). A/B fps (flush 200): [lightcull 1]=14.83 vs [lightcull 0]=14.20 (+4.4%).
- Com o corte a GPU termina o frame anterior ~16-18 ms apos o envio; a gravacao vai ate ~66-68 ms sem esperar:
  limite agora = thread de GPU (submit 53.3 ms, esperando o jogo 10 ms, present 4.4). Fase vertices 14.4 ms
  (era ~8-11): o corte custa ~4 ms de CPU/frame (caixa + amostra, 2 copias e 2 uploads por draw cortado).
- A169: capturas de tela lightcull 0/1/0/1 na mesma vista: diferenca media 0.97-1.29 entre modos = a mesma de
  dois quadros do mesmo modo (1.20-1.26); a diferenca ampliada so nas partes animadas (lava, fogo, agua, Kratos,
  contador). Usuario: alternancia de 10 s, "nao vi diferenca". lightcull fica ligado.
- A170 (`822ad8c9`): corte mais barato (amostra da caixa a cada 8 frames; so as luzes mantidas enviadas, nao o
  buffer inteiro) e o amostrador de PCs tambem na thread de GPU ("thread_gpu" no perfil.txt, fora dos totais da
  linha [PERFIL]) para ver por funcao os ~50 ms de gravacao.
- A170 na vista (corte ativo, 299 aceitos): thread de GPU amostrada (janelas 11-13, 8777 amostras): espera
  (svcWaitSynchronization) 14.7%; BindStageTextures 7.0, gow3_dk_draw 6.1, hashtable RangeKey/CachedRange 5.3,
  memmove 3.5, LightCullApply 3.2 (+ hashtable BoxKey 1.0), process_pm4 3.1, BindVertexInputs 2.7, ProgramSpec
  2.6, SrtWalkerRun 2.5, malloc/free ~6 (__malloc_update_mallinfo 2.3!), mutexLock/Unlock + __aarch64_read_tp
  ~5.4, svcSendSyncRequest 2.3, gow3_guest_readable 1.7, SampleSum 1.7. Custo espalhado, sem funcao dominante.
- mallinfo: HeapFreeMB (TextureMemoryPressure a cada 30 frames, watchdog, linha FPS) percorre o heap todo sob a
  trava do malloc (~12 ms por chamada): todas as threads que alocam param.
- A171 (`d67534ba`): HeapFreeMB guardado por 5 s; pilhas da thread de GPU (PC, LR e 3 retornos pela cadeia de
  quadros) em sdmc:/switch/gow3/perfil_gpu_pilhas.txt a cada 30 s.
- A171 na vista: durante a verificacao dos programas de luz a thread de GPU ficou 9-20% em svcArbitrateLock na
  trava do malloc (newlib, unica): a traducao aloca muito. Depois (janela 8, estado estavel) a disputa some.
  Estavel: hashtables 11.3% (CachedRangeFor 5.6, UploadShared 1.6, BindStageTextures 1.6, gow3_dk_draw 1.1,
  LightCullApply 0.8), malloc/free + travas ~10% (operator new: UploadShared/g_frame_ranges, ProgramSpec memo,
  oclusao em gow3_dk_draw; BeginFrame liberando os mapas do frame), memmove 4.9% (Upload: copia inerente),
  fsFileWrite 0.5% na thread de GPU. submit 54.5 ms, 14.6-15.0 fps.
- A172 (`9b287ffb`): FrameTable (enderecamento aberto, geracao por slot, sem alocacao; insercao falha a 3/4
  cheio -> como chave nao vista) para g_frame_ranges (2^15), g_occl_map e g_occl_main (2^13); memo do
  ProgramSpec em tabela direta 2^14 com etiqueta por epoca (sem nos, sem o clear de 65536); tabela direta 2^13
  na frente de g_range_cache (ponteiro do elemento, apagado em todo erase via RangeErase).
- A172 na vista (estavel): 16.5-16.7 fps (A171: 14.6-15.0, +12%); submit 47.5 ms (54.5); pior frame 77-78 ms
  (108-131), 0 acima de 100 ms; esperando o jogo 11.5 ms/frame. "cache de vertices 2 MB" = g_vcache_head (anel de
  320 MB que acabou de dar a volta), nao o uso: 1.74 M reusos, 34 envios.
- Perfil thread de GPU (janelas 14-15): malloc/free 10% -> 0.7%, mutex/tp 5.3 -> 2.7, trava 0; espera 19.6%.
  Restam: hashtables 7.1 (BindStageTextures 2.5, CachedRangeFor 2.4, LightCullApply 1.2, GetTarget 0.7), Upload
  memmove 4.3 (copia inerente), corpos gow3_dk_draw 7.7 e BindStageTextures 7.7, process_pm4 2.9, SrtWalker 2.8.
- Scripts de analise agora em tools/ (o scratchpad foi limpo): tools/perfil_gpu.py (funcoes | pilhas) e
  tools/live_ab.py (ab | static).
- Perfil da main na vista (A172, janelas 14-15; main = 85% de um nucleo): f_0x1a5e30 (WaitJobs) 29.7% e
  f_0x1c3470 21.4%, este quase todo em dois lacos de espera (L_0x1c3c20 e L_0x1c3fd0: while (*(u32*)(r12+0xc)
  == 0)). f_0x1c3470 e um parallel-for: pega itens por fetch_add em r12+4, chama r12+0x18 por item, desconta
  r12+8; quem termina o ultimo chama r12+0x20; os outros GIRAM ate r12+0xc virar != 0. => ~51% da main e
  espera por workers (~30 ms de trabalho real por frame). Workers: f_0x1e3aa0 (calculo vetorial) e f_0x175ce0.
- Hipotese: um worker no host 1 com um item do parallel-for fica congelado pelo SO enquanto a thread de GPU
  (0x2B, nucleo 1, ~80% dele) grava; a main gira no nucleo 0 esperando por ele (inversao de prioridade; mesmo
  mecanismo da brbDriver, ja fixada no host 2). Teste sem build: "pin WorkerThread 0|2" vs "pin WorkerThread -1"
  (A/B com abcmd), na vista de Hades.
- REGRESSAO "sangue e particulas do ataque de agua sumiram" (usuario, A172): lightcull 0, flipfirst 0, occl 0,
  vcache 0, specmemo 0 ao vivo: nada. A162 com sdmc no_tcache: sangue OK; A172 com no_tcache: sangue OK => o
  codigo esta certo; uma traducao velha/errada no tcache_r2.bin. TCacheVersion so tinha tamanhos de estruturas
  (nao o tradutor): traducoes de builds antigas seguiam valendo depois de mudancas no tradutor.
- A173 (`b0e2219e`): switch/gpulib/translator_hash.cmake (alvo translator_hash, a cada build) grava
  gow3_translator_hash.h com o MD5 das fontes do tradutor (shader_recompiler, gpu/shim, gow3_shader*,
  gow3_render_common*, spirv_glsl.cpp) so quando muda; TCacheVersion mistura GOW3_TRANSLATOR_HASH. Mudanca no
  tradutor -> cache recomecado sozinho. no_tcache e dk_gpu_prof apagados (fileDelete).
- Pos-processamento do GLSL em gow3_render_dk.cpp (AdaptForUam, ConvertToUbo...) NAO entra no hash: mudar ali
  exige subir a constante de formato em TCacheVersion a mao.
- Inicio sem cache (A172 + no_tcache, .logs/cold_9b287ffb_gow3.log): 440 programas; traducao 157 s de CPU, UAM
  265 s (587 modulos do dksh_pack); pronto em: mediana 18 s, p90 161 s, max 231 s; fila ate 125. Rajadas de 174
  e 105 programas ao entrar em areas novas.
- Comunidade (usuario): prefere esperar ate ~30 min de pre-carregamento a jogar com carregamento durante o jogo.
- PENDENCIA (usuario, 23/11): PRE-CARREGAMENTO de shaders ANTES de jogar (comunidade aceita ate ~30 min; cada
  fase e jogada uma vez, o cache montado jogando nao ajuda). Plano: (1) investigacao: varrer os arquivos do jogo
  (sdmc:/switch/gow3/game/...) atras de binarios de shader PS4 (rodape "OrbShdr"; so 23 estao no eboot) e medir
  quantos programas usados em jogo dariam para montar exatamente so pelos arquivos (pares VS/PS, entradas e
  saidas dos binarios, formatos de vertice/alvo, especializacao); (2) se der quase todos: traduzir e compilar
  tudo na primeira abertura / apos mudanca do tradutor, com tela de progresso, guardado no cartao (nada
  distribuido).
- pin WorkerThread 2 (vista): 19.40 vs 16.65 fps (+16.5%); pin WorkerThread 0: 15.70 vs 16.69 (pior). Falta luta.

### Pre-carregamento — investigacao (24/11)
- Copia local do jogo: <disco de trabalho>/gow3_extracted/CUSA01623 (48 GB); EXEC/WAD/PS4_LE: 408 WADs, 23.1 GB.
- tools/shader_scan.py (saida em out/shader_scan, so local, derivada do jogo): 135996 rodapes "OrbShdr" em 340 WADs
  (68 sem nenhum: WADs de IA). Os shaders estao DESCOMPRIMIDOS nos WADs. Codigo achado de volta pela primeira
  instrucao s_mov_b32 vcc_hi, imm (codigo + (imm+1)*8 = rodape); s_endpgm cai em BinaryInfo.length; hash FNV igual
  ao ShaderCode do renderer. Unicos: tipo 1 (VS) 738, tipo 0 (PS) 27206; pares VS->PS ADJACENTES 28231.
- Cruzamento com o tcache recriado na sessao (abertura do jogo, A173): 714 registros, 112 VS, 326 PS, 338 pares,
  341 pares+alvos (~2.1 especializacoes por par). Nos WADs: VS 98%, PS 99%, pares 99% (335/338) como ADJACENTES
  -> o pareamento VS/PS esta nos arquivos. Faltam 2 VS/2 PS (provavelmente os do eboot).
- Pares por WAD: mediana 60, max 1387 (BAS400); POS050 292 (58 usados na abertura), POS300 328 (60), POS900 341
  (68); compartilhados R_FX 180, R_UI 328, R_PERM 156, SHELL 143. Jogo inteiro 28231 pares: a ~1.2 s/programa =
  horas; por fase (~200-600 pares) = minutos com 3 nucleos.
- Em aberto: alvos (formatos) e especializacao (descritores: tamanhos de buffer -> UBO, tipos de textura,
  formatos de vertice/fetch) e registradores de runtime (entradas do PS) nao estao no par; ~2 variantes por par.
- A174 (`b8a76e24`, mesmo hash do tradutor da A173: o cache continua valendo): com sdmc dk_ingredients, o 1o draw de
  cada programa grava em sdmc:/switch/gow3/ingredientes.tsv: numero, hashes VS/PS, alvos, rect, spec, mascaras UBO;
  VSREG (settings, vs_output_control, clipper, step rates, clip off); PSREG (settings, ps_input_ena/addr,
  num_interp, z_export, depth_shader_control, barycentric) + PSIN (ps_inputs crus); COL (por alvo: dfmt/nfmt/conv/
  export/swizzle); FETCH (por atributo: semantica, dfmt/nfmt/dst/step/stride); VSBUF/PSBUF (stride/swizzle/
  formatado/dfmt/nfmt/dst/conv/cabe-como-UBO); VSIMG/PSIMG (tipo de vista/inteiro).
- Repositorios externos (24/11, git fetch; nada aplicado ainda):
  * GOW3rehooked (cuesta4, GPL-2.0+, mesmo EBOOT 1.02): AOT de shaders antes de jogar (tela de progresso, dividido
    em ate 4 aberturas, JIT de rede): "receitas" = campos da chave de traducao de cada variante (hash do codigo e do
    fetch, rsrc1/2, ps_input_ena/addr, col_format, cntl[32], mrt, spec), sem codigo do jogo (achado pelo hash nos
    WADs); assets/shader_cache/recipes-hash2-aes.bin (5.4 MB, "aes" = funcao de hash PieceHash, nao cifra) com as
    variantes de um jogo completo; "contratos" (shader_contract.*, shader_catalog) derivam variantes dos dados do
    jogo (material, passe, layout de malha). src/gpu/shaders/shader_{aot,recipes,contract}.*.
  * SpartanPort (base PC): gravacao paralela de draws por blocos em 2 threads "resolvers" (spec clean-room nos docs,
    19-20/11); profiler de CPU por thread; lista de shaders.
  * renut-nx / renut_nx_ultimate_base: "four-core mode" (docs/four-core-mode.md, de NetherSX2_nx): forwarder com
    main.npdm (CPU ids 0-3) via substituicao de ExeFS do Atmosphere em sdmc:/atmosphere/contents/<id>/exefs/main.npdm
    -> processo com 0xF; nucleo 3 (~55-70% livre) para audio e compilacao UAM; svcSetThreadCoreMask embrulhado para
    tirar o nucleo 3 das mascaras amplas. Tambem: cache DKSH pre-compilado no PC (tools/deko3d_variant_cache.py --uam),
    indice do cache DKSH (abertura de 100 s), "command stage" do deko3d numa thread.
  * deko3d: 1 commit (viewportFlipY invertido). gow3_android: correcoes Vulkan. uam/dekotools/sys-botbase/LibAtrac9:
    sem mudancas.

## PENDENCIAS (ordem combinada com o usuario, 24/11)
1. PRE-CARREGAMENTO de shaders antes de jogar: para desenvolvimento, usar as receitas do GOW3rehooked
   (recipes-hash2-aes.bin, GPL, autorizado pelo usuario) + os dados da A174 (ingredientes.tsv) + a varredura dos
   WADs (tools/shader_scan.py). Meta final: RECEITAS PROPRIAS (geradas por nos), nao as deles.
2. MODO DE 4 NUCLEOS (forwarder + main.npdm com CPU ids 0-3 via ExeFS do Atmosphere; renut-nx docs/four-core-mode.md):
   compilacao (traducao + UAM) e audio no nucleo 3.
3. GRAVACAO PARALELA de draws por blocos (spec clean-room do SpartanPort, 19-20/11).
- Outras: pin WorkerThread 2 so sem compilacao pendente; cortes pequenos na gravacao (texturas, caixas do lightcull).
- Pre-carregamento, analise da A174 (inicio ate o Poseidon, sdmc ingredientes.tsv): 714 programas -> 657 conjuntos de
  ingredientes distintos (o resto: o mesmo shader em outro endereco); 552 pares, 461 com 1 variante, 79 com 2, 10 com
  3, 2 com 4. O que varia dentro de um par: FETCH (formatos/passo de vertice) em 78 pares, mascara UBO do VS em 10,
  alvos em 4. Por codigo de shader TUDO o resto e fixo (VSREG, VSBUF, VSIMG, PSREG, PSBUF, PSIMG).
- Receitas do GOW3rehooked x nossos programas (tools/recipes/hashmap.cpp: nosso FNV e o hash AES deles por shader
  dos WADs, out/shader_scan/hashmap.tsv): 99.9% dos 12115 codigos das receitas achados nos WADs; dos nossos, 158/160
  VS e 485/520 PS tem receita. PS: ps_input_ena/addr/cntl[] batem em 672/672 programas; VS: formatos de vertice
  (vfmt dfmt/nfmt/dst) batem em 710/710 (tools/recipes/compare_vs.py). Receitas: 13957 PS, 899 VS, 9 CS, 6887
  pipelines; os VS trazem o fetch shader gerado pelo motor.
- PASSO 1 FEITO: registradores de estagio nos WADs (tools/recipes/stage_regs.py -> out/shader_scan/stage_regs.tsv):
  cabecalho Gnmx "ligado" antes do codigo (layout do Header() do shader_catalog.cpp do GOW3rehooked: +3 slots de
  uso, +8 deslocamento ate o codigo, +12 0xffffffff, +16 registradores): PS rsrc1 rsrc2 z_format col_format ena addr
  in_control baryc db_shader_control cb_shader_mask; VS rsrc1 rsrc2 vs_out_config pos_format pa_cl_vs_out_cntl.
  Achado em 27944/27944 shaders; contra a A174: PS rsrc1/ena/addr/num_interp/z_export/db_shader_control/baryc e VS
  rsrc1/pa_cl_vs_out_cntl batem 100% (520 PS, 158 VS).
- Buffers na A174: PS 0 ou 1 (16/0/14/7/4567, buffer de constantes); VS: "s" (flat), 16/0/14/7/4567, 64 formatado
  4/7/4001, 48 4/7/4001 (luzes), 64 nao formatado. Imagens: tipo 9 (2D), 13, 10, sempre float.
- GOW3rehooked shader_catalog.cpp tambem le dos WADs: registros de tecnica (0x770001: shaders ligados, declaracao
  de vertice com formatos por slot, texturas), materiais (blend), malhas (streams/passo), DDS -> base para as
  NOSSAS receitas derivadas dos dados.
- PASSO 2 (ferramenta de PC), em andamento: tools/aot (build.sh no podman gcc:15 = GCC 15 como o devkitA64 15.2):
  o tradutor inteiro (shadPS4 + sirit + SPIRV-Cross + gpulib/shim incl. gow3_render_dk.cpp) compilado para x86-64
  com -D__SWITCH__ -DGOW3_AOT_HOST; tools/aot/include sobrepoe common/arch.h (ARCH_ARM64) e ir/passes/srt.h (caminho
  do console: walker em bytecode) SEM tocar nas fontes do tradutor (o hash delas e a versao do cache);
  dk_stubs.cpp (gerado do deko3d.h) e host_stubs.cpp no lugar de deko3d/libnx/runtime. gow3_render_dk.cpp:
  CachedProgramRecord() (registro do tcache, usado pelos dois) e, so com GOW3_AOT_HOST, Gow3AotTranslate (PrepareProgram
  com fotos de descritores, devolve GLSL, hashes de modulo, registro e o layout dos recursos no buffer achatado).
- tools/aot/aot_main.cpp "validar": de cada programa da A174 remonta registradores (cabecalhos dos WADs + ingredientes),
  memoria (slots de uso Gnm: Imm T#/S#/V#, tabelas de recursos/buffers de vertice, fetch shader das receitas, EUD) e
  descritores (2 passadas: layout, depois foto), traduz e compara com o tcache do console. Versao do cache IGUAL
  (e92db38e44c8bc4b). Resultado: 552 traduzidos, especializacao igual em 534, registro identico (spec + modulos) so
  em 34 (os pequenos). Campos de T# (formato, swizzle) nao mudam o GLSL; S# force_unnormalized (palavra 0 bit 15)
  muda. No console o mesmo VS gera modulos diferentes por PS (MatchInterpolation?), aqui nao.
- A175 (`f8a360be`, mesmo hash do tradutor): ingredientes com VSFLAT/PSFLAT (buffers achatados crus), VSSMP/PSSMP
  (S# crus) e FETCHV (V# de vertice por sgpr/offset) para reproduzir a traducao exata; GLSL dos 40 primeiros programas
  retraduzido em segundo plano com a foto do draw em sdmc:/switch/gow3/aot_glsl/<vs>_<ps>_<alvos>_{vs,ps}.glsl.
- A175 na abertura ate a morte do Poseidon: 1056 programas com VSFLAT/PSFLAT/FETCHV/S#, GLSL real de 37 (74 arquivos).
  Ferramenta em modo exato (AOT_EXACT=1: buffers achatados do console + V# de vertice do console; so o ponteiro do
  fetch shader trocado pela copia local): 497/726 registros identicos (eram 34 com descritores sinteticos).
- Causa achada: gow3_dk_init faz AmdGpu::no_msaa = true (imagens multiamostradas lidas como 2D); a ferramenta agora
  tambem. Depois disso 54 de 66 arquivos de GLSL batem byte a byte com o console.
- [CORRIGIDO abaixo: os 215 eram ordem de avaliacao x86, nao fetch shader] Restam 229: 215 com VS e PS diferentes = fetch shader (gerado pelo motor por declaracao de vertice; o das receitas
  do GOW3rehooked para esse VS tem outro layout: os V# exatos do console, indexados por sgpr/offset do fetch real, nao
  encaixam e o tradutor cai nos padroes; ex. 944c... le pesos/indices de osso (ivec4) no console e constantes aqui);
  14 so com o PS diferente: as mesmas contas em outra ordem (_422/_423 trocados) = ordem de avaliacao de argumentos
  do GCC em x86-64 vs AArch64 (a ferramenta e deterministica entre execucoes no PC).
- Proximo: A176 registrando o codigo do fetch shader real (receitas proprias exatas); tradutor rodando como ARM64 (qemu-
  user no PC: qemu-user-static-aarch64) ou no proprio console; gerar o fetch shader da declaracao de vertice (como o
  Gnmx do motor) para programas nunca vistos.
- ARM64 no PC (sem VM; o virt-manager so tem qemu-system-x86_64 e KVM nao acelera ARM): em <disco de trabalho>/arm64
  qemu-user-static-aarch64 10.1.5 (RPM do Fedora extraido, qemu/usr/bin/qemu-aarch64-static, sem binfmt nem root) e
  Arm GNU Toolchain 15.2.rel1 aarch64-none-linux-gnu (GCC 15.2.1, sha256 oficial conferido). build.sh aceita CXX,
  AOT_OUT e AOT_LDFLAGS; binario estatico em out/aot_build_arm64 (build 2 min, validacao 1m45 sob qemu).
- RESULTADO ARM64 modo exato: 725/726 registros IDENTICOS ao tcache do console (spec + modulos). Os 215 "VS e PS
  diferentes" do x86 eram a ordem de avaliacao de argumentos (mesmas contas), nao o fetch shader. Unico diferente:
  f19201134c6ef9ee/dcdf7bb04531e855 (fetch com 7 atributos iguais; a investigar). 3 dumps de GLSL do console (944c...,
  9979...) diferem do registro do proprio console: o dump le os V# vivos (ReadUdReg), o registro e de outra sessao.
- Modo sintetico (descritores montados pela ferramenta, sem A175) sob ARM64: 46/726 identicos, spec igual em 700 =>
  algo alem da spec muda o GLSL (suspeita: tamanhos de buffer -> blocos uniformes gow3u vec4 data[N]). Proximo:
  ablacao descritor a descritor (foto exata, troca um pelo sintetico) para saber quais campos entram nas receitas.
- UAM ARM64: tools/uam_build/build_switch.py com UAM_ARM64_LINUX=<toolchain> (no container gow3-uam-build, toolchain
  montado em /arm) -> out/uam_arm64/gow3_uam.o; build.sh AOT_UAM_OBJ=out/uam_arm64/gow3_uam.o (sem ele: uam_stub.cpp).
- tools/aot "gerar <WADs> <hashmap> <ingredientes> <tcache do console> <receitas> <saida>": tcache_r2.bin (GTC1 + versao
  + registros) e dksh_pack.bin/.idx (GDKX 1) no formato do console. Com a A175 (AOT_EXACT=1): 726 programas, 915
  modulos (4.1 MB), 3m33 sob qemu (UAM 108 s, serial), 0 recusados. Saida em out/aot_gerado.
- Registros: 0 identicos byte a byte (ponteiros da sessao e lixo nas folgas: static_vector sem uso, unioes do
  RuntimeInfo), mas a linha de ingredientes inteira (recursos, mascaras, registradores, descritores) bate em 724/725
  dos programas de modulos iguais (o outro: FETCHV vazio no console). Backup do tcache do console pos-A175 em
  out/backup_console/pos_a175 (md5 92231fb5); entradas da A175 em out/aot_inputs.
- Teste no console (a fazer): sys-botbase fileMkdir/fileRename (tcache_r2.bin, dksh_pack.* -> backup_pos_a175/ no SD),
  put dos 3 arquivos gerados, dk_ingredients desligado; medir "[deko3d] cache de traducao: N programas" e
  "X do cache, Y traduzidos" na abertura.
- TESTE NO CONSOLE (cache gerado, 726 programas) ate a vista de Hades: 726 lidos, modulos em 353 ms; 449 traduzidos
  na hora = 157 variantes gravadas na A175 que a ferramenta pulava (dedup por chave; CORRIGIDO: chave+spec ->
  out/aot_gerado2, 857 programas, 856 identicos) + 47 variantes novas + 174 programas so do cache antigo (Hades,
  sessoes anteriores) + 71 nunca vistos. Nenhum registro gerado recusado (0 com mesma spec). Backup do cache do
  console no SD: switch/gow3/backup_pos_a175/; dk_ingredients renomeado para dk_ingredients.off.
- ABLACAO (AOT_ABLATE, 56 programas): so 2 bits mudam o GLSL: S# palavra 0 bit 20 (force_degamma) e bit 15
  (force_unnormalized), ambos FORA da spec (o cache do console pode reaproveitar programa com degamma diferente!).
  Modo sintetico + so esses 2 bits do console (AOT_SMP_MASK=108000): 831/857 identicos (era 54). Os 26 restantes:
  spec diferente por mascara UBO do VS (console 2, ferramenta 3): o buffer 0 do VS (VSBUF "64/0f/4/7/4001/0/1")
  vira UBO aqui; tamanho do V# sintetico (BufferFrom: 4 KB se ubo=1) vs o real. Proximo: olhar ConvertToUbo/UboMask
  e o num_records real; depois tirar degamma/unnormalized das receitas (SlotSpec degamma/unnormalized do G3RP) e
  gerar programas nunca gravados.
- Os 26: a linha VSBUF marca "cabe em UBO" com GetSize() <= 64 KB, verdade tambem para buffer VAZIO; UboMask exige
  size && size <= 64 KB. A ferramenta agora usa a mascara ubo0/ubo1 da linha (campos 6/7): bit "cabe" sem bit na
  mascara = num_records 0. Resultado modo sintetico (so linha A174 + S# bits 15/20, AOT_SMP_MASK=108000): 856/857
  identicos (o mesmo f192.../dcdf... do modo exato). => NOSSA RECEITA = linha de ingredientes A174 (regs, PSIN, COL,
  FETCH, VSBUF/PSBUF, VSIMG/PSIMG, mascaras UBO) + degamma/unnormalized por sampler; sem descritores crus.
- Receitas GOW3rehooked: 13968 tipo 1, 897 tipo 3, 6887 tipo 4 (pipelines, 144 bytes, 5828 pares distintos). Os dois
  primeiros u64 do pipeline NAO sao hashes de codigo (0 nos WADs): referenciam receitas por outra chave (a decodificar
  no fonte do GOW3rehooked). Dos 721 pares VS/PS da A175, 680 tem receita do VS e do PS.
- Proximo: conversor pipeline G3RP -> linha de ingredientes (nossa receita) e validar contra os 857 da A175; depois
  gerar o jogo inteiro.
- Formato G3RP decodificado (GOW3rehooked src/gpu/shaders/shader_recipes.*): pipeline = {vs Id, ps Id, gs_mask,
  FixedPipelineState 112 B (VkFormat color_formats[8], depth, stencil, color_count, samples, topology, flags...),
  scene_log2}; Recipe::Id = XXH3_64bits_withSeed(spec, XXH3_64bits(head 200 B com reserved bit16 zerado)).
  tools/recipes/recipe_dump.cpp -> out/shader_scan/recipes.tsv + pipelines.tsv (14865 receitas; 6881/6887 pipelines
  ligam VS e PS). SlotSpec por slot (Analysis.slots: textura/storage/sampler, depois os V# de load_format).
- Mapeamento slots deles -> nossos recursos: intercalar imagem,sampler na ordem de aparicao (zip) acerta 751/769 casos
  informativos (Dim deles: D2=1 Cube=5 D2Array=3 D2Ms=6; nosso 13 = Color2DArray inclui cubo; 9 inclui MSAA por
  no_msaa); os 18 restantes leem textura sem sampler (precisa enumerar intercalacoes e recusar as ambiguas).
- Cobertura: pipelines do GOW3rehooked tem o par VS/PS de so 340/730 programas da A175; os pares adjacentes dos WADs
  (shader_scan pairs.tsv) tem 718/721. WADs: 28231 pares, 11882 com receita de VS e PS, 46020 combinacoes de variantes
  (690 VS, 11418 PS). Alvos de cor: VkFormat 43 = 8_8_8_8 nfmt 9 (srgb), 37 = nfmt 0; exp 4.
- Decisoes pendentes antes do gerador completo: (1) degamma/unnormalized do S# fora da spec (mapeamento errado seria
  aceito pelo console sem traduzir de novo; tambem e bug latente do console) -> colocar na spec; (2) registros ~16 KB
  (folgas de static_vector) x ~15-25 mil programas = 250-400 MB > limite de 256 MB do tcache e da RAM -> registro
  compacto ou indice + leitura sob demanda.
- A176 (`46dcfdc0`, nao instalada ainda): (1) SamplerModes: S# palavra 0 bits 15/20 de cada sampler dos dois estagios
  na spec (g_spec_sampler_modes; a ferramenta desliga com AOT_OLD_SPEC=1 para comparar com caches antigos);
  (2) registro compacto: listas do InfoPersistent como contagem + elementos (PutInfo/GetList; registro 17 -> 6.8 KB);
  (3) versao do cache formato 7; (4) cache AOT: tcache_aot.bin (GTA1) + tcache_aot.idx (GTI1, entradas de 48 B)
  so o indice na memoria (g_aot_index), registros lidos do SD quando um draw pede a chave (PullAotRecords em
  TryCachedProgram) e somados a g_tcache; modulos sob demanda pelo pacote. Log: "cache AOT: N programas em K chaves"
  e "... registros AOT lidos" na linha do cache de traducao.
- Ferramenta: modo receita (linhas de tools/aot/receitas.py com RVS/RPS/RFETCH + PSIN/COL): ApplyRecipe mapeia slots
  deles (merges imagem/sampler; zip quando ambiguo) em imagens (tipo cru pelo Dim, nfmt pela classe/srgb), samplers
  (bits 15/20), V# de vertice (formatos; stride nao importa) e buffers formatados; os que eles nao contam (tbuffer)
  e os nao formatados recebem o V# que o jogo da aquela posicao (STRIDE ENTRA NA SPEC: VS buffer 2 = 48, resto 16;
  formatados 0 = 64/32f.x, 1 = 16/xyzw, 2 = 48/32f.x). Validacao contra a A175 (AOT_OLD_SPEC): 704-716 de 861
  variantes refeitas exatamente so das receitas (faltam: 44 buffer formatado 0 vazio no jogo, 16 variantes de
  vertice que as receitas nao tem, pares sem receita).
- receitas.py: pares dos WADs x variantes; pares com pipeline gravado: so as variantes desenhadas juntas; sem
  pipeline: produto e alvos candidatos por formato de exportacao (sem o 2o alvo nao escrito: --segundo-alvo).
  Jogo inteiro: 55088 linhas (11882 pares; 16349 pares sem receita). gerar_tudo.sh (12 processos qemu) + juntar.py.
  A175 exata separada em out/aot_a175 (857 programas) para juntar primeiro.
- GERACAO DO JOGO (2026-11-24): receitas_jogo.tsv 55088 linhas -> gerar_tudo.sh 12 processos, ~36 min. O /home ENCHEU
  (304/306 GB): os pedacos 4 e 11 ficaram com gravacao falha no meio (indice desalinhado a partir do registro ~200);
  refeitos em 12 sub-pedacos (459 s) no disco Games. Saidas agora em <disco de trabalho>/arm64/aot
  (out/aot_jogo e link para jogo/). juntar.py pula registros cortados. FINAL (Games/arm64/aot/final): 54008 programas
  (A175 exata primeiro + receitas), tcache_aot.bin 391 MB + .idx 2.6 MB, 12761 modulos (dksh_pack 61 MB), versao
  9c86937d61edf829 (= A176); todos os registros conferidos (chave) e todos os modulos com cabecalho DKSH.
- Instalar A176: NRO por sys-botbase; tcache_r2.bin e dksh_pack.* do SD renomeados para backup; os 4 arquivos do
  final por DBI MTP (MTP nao sobrescreve).
- Teste A176 (usuario): objetos do cenario piscando/deslocando "como a saia"; pediu limite de 30 fps (comunidade:
  estabilidade em vez de pico). Docker Desktop: ~/.docker/desktop/vms/0/data/Docker.raw (84 GB, parado desde 26/08)
  apagado com autorizacao; /home 89 GB livres. Imagens podman sem uso removidas (2 orfas, gcc:14, maven).
- Analise do pisca: cada VS tem um unico fetch shader nas receitas (690 de 690), entao nao e troca de fetch shader;
  na validacao os casos "spec igual, modulo diferente" (7) sao todos bits de sampler, que a A176 ja separa. Hipotese:
  o mesmo problema antigo da saia (paleta/constantes lidas fora do quadro) ficando visivel em mais objetos porque
  os programas agora existem de imediato; ou variante de buffer vazio alternando. Precisa A/B: dk_no_aot.
- A177 (`4b3e2198`, mesma versao de cache): dk_fps_cap (30/20) + live "fpscap N" (dkSwapchainSetSwapInterval 2/3,
  aplicado antes do present); dk_no_aot desliga o cache AOT.
- PISCA (A176/A177) RESOLVIDO na A178 (`5372cb24`): SpecOfInfos (conferencia de variantes, ValidateVariant) calculava a
  spec sem os modos de sampler que a A176 pos em ProgramSpec -> todo programa com degamma/unnormalized parecia outra
  variante inexistente e o draw era pulado ("draws pulados 2452" em 300 frames no menu; letra "N" de "Novo Jogo"
  sumindo na captura; objetos do cenario piscando). Teste: vcache 0 nao mudou; dk_no_aot nao mudou (pisca ate no
  menu). Correcao: MixSpec() unica para os dois caminhos. Spec igual a da A176: cache AOT continua valido.
- A179 (`a380174d`): NOSSAS RECEITAS. Todo programa traduzido na sessao (nem no cache AOT nem no tcache_r2:
  DkProgram::translated, marcado depois de SaveCachedProgram) vira, no seu primeiro draw completo, uma linha em
  sdmc:/switch/gow3/receitas_proprias.tsv (LogOwnRecipe): a linha de ingredientes sem VSFLAT/PSFLAT/FETCHV (enderecos
  da sessao) + RFETCH (palavras do fetch shader, GetFetchShaderCode, size em bytes inclui o s_setpc). Desliga com
  dk_sem_receitas. Contador "receitas proprias" na linha do cache de traducao.
- Ferramenta: RFETCH vale para qualquer linha (receitas deles e nossas); bits 15/20 do S# das linhas (VSSMP/PSSMP)
  aplicados por padrao (AOT_SMP_MASK muda). Simulacao com a A175 sem os campos crus: 1035/1040 identicos (spec
  antiga). Fluxo: baixar receitas_proprias.tsv -> gow3_aot gerar -> juntar.py com o final anterior -> SD.
- FERRAMENTA DA COMUNIDADE (2026-11-24): modo "preload" da ferramenta (aot_main.cpp; binario gow3_preload chama direto):
  scan dos WADs (FNV + hash AES do GOW3rehooked, pares VS->PS adjacentes) -> linhas de receita (porte do receitas.py,
  com xxHash 0.8.3 vendorizado em tools/aot/include para os Ids) -> N processos "gerar" (posix_spawn de si mesmo,
  progresso por AOT_PROGRESS) -> juntar (porte do juntar.py). Build x86-64 estatica: UAM x86 (build_switch.py
  UAM_HOST=1 -> out/uam_x86), build.sh com AOT_OUT=out/aot_build_x86 AOT_UAM_OBJ=out/uam_x86/gow3_uam.o
  AOT_LDFLAGS=-static no podman gcc:15; strip -> out/release_preload/gow3_preload (9.5 MB) + README.txt (ingles,
  copia em tools/aot/README_preload.txt).
- Teste no PC: jogo inteiro em 7m42 (12 threads, nativo) -> 53855 programas, 12695 modulos, 451 MB, versao
  9c86937d61edf829. Contra a geracao ARM: os 53855 (chave+spec) estao todos na ARM (que tem +153 da A175 exata);
  modulos identicos em 78% (o resto: mesma conta em outra ordem, x86). Saida em Games/arm64/aot/x86_teste.
- Falta: teste no console com o cache x86; Windows nativo (por ora WSL2); distribuir junto com cada NRO (versao).
- Teste do cache x86 (A179, 25/11, 43 min ate depois da vista de Hades): 1500 do cache, ~190 traduzidos, 2147
  registros AOT lidos, 60 receitas proprias; sem defeito visual relatado; "pouco carregamento de SH" (meta: pouco ou
  muito rapido). Receitas proprias: 32 pares sem receita do GOW3rehooked, 19 variantes de chave existente, 8 alvos
  (2o alvo nao escrito), 1 par fora dos WADs adjacentes. Regeradas com gerar x86: 59/60 com a spec do console.
- Problema achado: trocar o pacote de modulos perdeu os modulos compilados pelo console (o tcache_r2 ainda os nomeia);
  PreloadModules procurou um a um em dksh/ (milhares de arquivos): 170 modulos em 14.8 s, primeiro programa pronto
  em 66 s. A180 (`174c56df`): PreloadModules nao procura arquivo solto com pacote do PC (como LoadModule); cache
  AOT: tcache_aot.bin precisa ter cabecalho GTA1 com a versao do indice, e cada registro a chave do indice
  (g_aot_mismatch). juntar.py: pasta so com dksh_pack (o pacote do console baixado do SD) soma os modulos dele;
  confere chave dos registros e cabecalho DKSH dos modulos.
- CICLO: baixar receitas_proprias.tsv + dksh_pack.* do SD -> gerar (x86, segundos) -> juntar.py (A175 + jogo +
  proprias + pacote do console) -> mover os antigos no SD para backup (conferir que sairam!) -> copiar -> md5.
- A181 (`5eecf533`, nao instalada): MODO DE 4 NUCLEOS (renut-nx docs/four-core-mode.md, apos NetherSX2_nx).
  switch/source/four_core.c: four_core_init() no inicio do main (mascara de nucleos; se o programa e um forwarder do
  Sphaira desta NRO -- SHA-256 do caminho escrito duas vezes, 05xxxxxxxxxxx000 ou 01xxxxxxxxxxe000 -- grava o NPDM
  de 4 nucleos em sdmc:/atmosphere/contents/<id>/exefs/main.npdm; no takeover nada e gravado). NPDM nosso:
  switch/forwarder/gow3_forwarder.json (estrutura do NPDM do renut/NetherSX2: CPU 0-3, espaco de enderecos 39 bits,
  prioridades 28-59, todos os servicos/syscalls) -> npdmtool -> switch/forwarder/main.npdm -> embutido em
  switch/source/forwarder_npdm.h (ACI0 0x340, ACID 0x80; o id e trocado em ACI0+0x10 e ACID+0x210/0x218).
  Com o nucleo 3: traducao e UAM (ja previstos), escritor do SD, log, I/O, watchdog, perfil e controle vao para ele
  (four_core_background); jogo e GPU ficam em 0-2. [NUCLEOS] mede o n3; sdmc:/switch/gow3/sem_nucleo3 deixa o n3 livre.
  Id esperado do forwarder de sdmc:/switch/gow3/gow3_switch.nro: 05D9818CE3E49000 (ou 01D9818CE3E48000 no modo jogo
  nativo); a mesma conta da 05D6EA1333487000 do banjo-nx (conferida).
- Sphaira "Install Forwarder": "falha ao analisar NRO" -- a NRO nao tinha secao ASET (icone + NACP): o Makefile nunca
  passou --icon/--nacp ao elf2nro (o hbmenu nao precisa). Makefile: NROFLAGS += --icon=$(APP_ICON) --nacp=$(OUTPUT).nacp,
  $(OUTPUT).nro depende do .nacp; icone proprio switch/icon.jpg (texto "GOW III / NX / port", sem arte do jogo; sem
  ele o default do libnx). A181b `966c8382`: mesmo codigo da A181 (ELF igual, so a secao ASET no fim).
- MODO DE 4 NUCLEOS FUNCIONANDO (25/11): forwarder do Sphaira (Address Space 39-bit, "Nucleos da CPU" 4 -- o Sphaira
  ja tem a opcao; o nosso NPDM fica de reforco) com id 05D9818CE3E49000 = o calculado. Log: "[NUCLEOS] processo com
  nucleos 0xf; threads de fundo no nucleo 3; NPDM de 4 nucleos no lugar". Carga: n0 92-97% (so jogo h0), n1 80%
  (gpu ~50% + h1 ~30%), n2 66-75% (h2), n3 37-42% (sistema + nossas threads de fundo; traducao 0-3% nessa sessao).
  Ganho: compilacao/traducao de shaders e E/S fora dos nucleos do jogo; o gargalo continua a thread principal do jogo
  (h0 ~97% do n0).
- A182 (`f510ac22`, instalada 25/11): CACHE EXTRA. O console le tambem tcache_aot_extra.bin/.idx (mesmo formato;
  g_aot_files[2], AotRef{file, offset, size}) e o pacote dksh_extra.bin/.idx (so leitura, depois do dksh_pack).
  tools/aot/extra.py: da geracao das receitas proprias -> tcache_aot_extra.* + dksh_extra.* (so os modulos que faltam
  no pacote principal). RODADA: swbot get receitas_proprias.tsv -> gow3_aot gerar (x86, segundos) com todas as
  receitas proprias -> extra.py -> swbot put dos 4 arquivos (sem DBI, sem os 400 MB). Primeira: 99 programas (730 KB),
  23 modulos novos (118 KB) das receitas 1 (60) + 3 (47; inclui as 42 da 2).
- PENDENCIAS: (1) gravacao de draws em paralelo (nucleo 3 com ~60% livre); (2) RESOLUCAO DINAMICA (ideia do
  usuario com o limite de 30 fps): GPU 26-33 ms nas cenas pesadas (sem folga), folga nas leves; precisa alvos no
  tamanho maximo + escala por quadro (viewport/scissor e coordenadas de amostragem), hoje o tamanho e fixo na criacao
  (GetTarget/g_scale); (3) geracao do cache no console; (4) Windows nativo do gow3_preload.
- Medida antes da gravacao paralela (logs A180 37 min e A181): janelas < 27 fps = 43%, quadro ~44 ms com GPU 30-33 ms
  e gravacao ~17 ms/quadro (thread de GPU, nucleo 1, em paralelo); host 0 a 97% de um nucleo; [PERFIL]: main 28% das
  amostras (3 nucleos), WT0 15%, brbDriver 10-16%, WT1 10%; topo do pc_elf = svcWaitSynchronization (espera), depois
  o parallel-for f_0x1c3470 e o giro f_0x1a5e30. => o gargalo e a CPU do jogo (host 0), nao a gravacao.
  Agendamento: corrotinas cooperativas em 3 hosts; main fixa no host 0, brbDriver no 2, o resto em qualquer host --
  inclusive o 0, onde main espera o worker ceder.
- A183 (`3235f2f0`): MAX_HOSTS 4, 4o host no nucleo 3 no modo de 4 nucleos (tres_hosts no SD volta a 3); live
  "h0excl 0|1": host 0 so para as threads fixadas nele (main); [NUCLEOS] mostra "jogo h3". Testar por A/B ao vivo
  (abcmd 10 "h0excl 0 | h0excl 1"; pin brbDriver 3/2) e 3 x 4 hosts na mesma cena.
- A183 na vista de Hades (25/11, forwarder, 4 hosts): "jogo h3 36%", n3 78%, n1 92% (gpu 80%), 17.5 fps.
  A/B h0excl 0/1: 17.82 / 17.62 fps (sem diferenca). flush 200/0: 17.46/17.65; com flush 0 a GPU pura = 43.5-44.7
  ms/quadro (2500-2750 draws, ~16-17 us/draw); a thread de GPU grava ~44 ms/quadro (fases: vertices 12.4, texturas
  9.6, programa 8.5, buffers 5.8, chamada 2.1, estado 1.7, alvos 1.5) e ainda espera o jogo ~9 ms e o present ~4 ms
  -> quadro ~57 ms. Aqui o caminho critico E a gravacao; teto da GPU ~22.7 fps. Gravacao pela metade -> ~22 fps
  (+25%), limitado pela GPU. Alternativa mais barata: cortar as fases (vertices/texturas/programa) antes de paralelizar.
- Perfil da thread de GPU na vista de Hades (A183, janelas 14-19, por linha via addr2line): g_textures.find (std::map
  com chave par) ~600 amostras; CachedRangeFor (faltas de cache de memoria) ~480; fill das 32 escalas x 2 estagios
  ~210; maior indice escalar ~280; FrameTable probes ~220; LightCullApply ~230 (fica: economiza GPU); ShaderCode 2.7%.
- A184 (`4ecbed11`): frente direta do g_textures (geracao a cada erase), frente do g_targets (sem erase: o tamanho e
  a geracao, misses tambem), escalas so ate a maior unidade usada, MaxIndex com NEON, ShaderCode direto (8 palavras
  de conferencia por quadro, hash inteiro a cada 64 quadros). Comparar com A183 na vista de Hades: 17.5-17.8 fps,
  gravacao ~44 ms/quadro.
- A184 TRAVOU o console inteiro no inicio (reinicio forcado; log cortado no carregamento dos WADs, o resto lixo do SD;
  status.txt sem escrita nessa sessao). Causa provavel: o 4o host da A183 no nucleo 3 com prioridade 0x2C (igual ao
  escritor do SD e ao watchdog; o Horizon nao preempta prioridades iguais) executando codigo do jogo, que gira em
  esperas no carregamento -> toma o nucleo do sistema. O renut-nx so poe audio e compilacao (0x3B) no nucleo 3.
- A185 (`7236d4e7`, instalada): 4o host so com sdmc:/switch/gow3/quatro_hosts, e entao com prioridade 0x3B (fatiada,
  a mais baixa). Mantem os cortes da A184.
- A185 na vista de Hades: 18.2-18.4 fps (A183: 17.5-17.8, +~4%); gravacao 42.2 ms (43.8), fase de texturas 7.3 ms
  (9.6), vertices 13.4, programa 8.2; perfil: BindStageTextures 6.9 -> 3.1%, hashtable 6.1 -> 3.5%, ShaderCode
  2.7 -> 0.9%. A/B vstable 8/32: 18.33/17.96 (sem ganho; fica 8). Sem travamento na abertura com o host 3 desligado.
- Luta inicial (A185): 21-22.5 fps, quadro 44-47 ms, GPU 31-34 ms, gravacao 22-24 ms, thread de GPU esperando o jogo
  ~20 ms/quadro, n0 98%. Perfil das threads do jogo (ultimas 3 janelas): main 14.6% f_0x1c3470 (parallel-for) + 9.3%
  f_0x1a5e30, ambas em linhas de giro (back-edge com spin_counter & 0xFFF -> x64_spin_yield); WT0 24% f_0x1e3aa0
  (NEON/x64simd: trabalho) + 13.7% f_0x1e3840 (74% num giro). Nucleos: h0 98, h1 ~30 (dividindo o n1 com a thread de
  GPU 0x2B, que o interrompe), h2 77 (brbDriver + workers). Hipotese: o worker com item do parallel-for no host 1
  fica parado pela thread de GPU e a main gira.
- A186: live "gpucore 1|3" move a thread de GPU de nucleo (svcSetThreadCoreMask; 3 so com o nucleo). A/B na luta.
- A/B A186 na luta (gpucore 1 | 3): 23.39 / 26.49 fps (+13%; falhas de audio 2 / 0); com a thread de GPU no n3: h0
  84-86% (era 98), h1 40-47% (era ~30), n3 71-85%. MAS: usuario viu atraso e travadas no menu HOME e no overlay e o
  audio falhou depois (a thread de GPU a 0x2B no nucleo do sistema); e inimigos morreram durante o teste (carga caindo).
  Revertido ao vivo para o nucleo 1.
- A187 (`36e36b7f`, instalada): live "gpuprio N" e "gpumodo 0|1|2" (0 = n1 0x2B como sempre; 1 = n3 0x2D, abaixo das
  threads do sistema; 2 = n3 0x2B) para A/B numa cena de carga constante, com o usuario conferindo menu/overlay/audio.
- A/B A187 na vista de Hades (gpumodo 0 | 1): 17.51 / 16.41 fps; e com a thread de GPU no n3 mesmo a 0x2D o menu HOME
  e o overlay nao abriam ou demoravam, e o sistema TRAVOU ao ir ao menu. CONCLUSAO: carga pesada continua nossa no
  nucleo 3 (thread de GPU, hosts) trava o sistema em qualquer prioridade; so threads de fundo leves la.
- A188 (`fda57540`): live "hosts <prefixo> <mascara>" (hosts permitidos por thread; 5 = hosts 0 e 2 para os workers,
  fora do host 1 que a thread de GPU interrompe); compilacao/traducao no nucleo 3 com prioridade 0x3B (fatiada,
  como o renut). Testar A/B "hosts WorkerThread 7 | hosts WorkerThread 5" na luta e na vista.
- A/B A188 "hosts WorkerThread 7 | 5": vista de Hades 18.23 / 20.85 fps (+14%, h1 11%, gpu 81%); luta inicial 21.03 /
  21.93 (+4%, sem piora). A189 (`abb4a808`): WorkerThread* nascem com hosts 0+2 (com 3 hosts); workers_todos_hosts desliga.
- Revisao dos repos (25/11, git fetch): GOW3rehooked v0.2.3/v0.2.4 (recipes-hash2-aes.bin NAO mudou; correcoes de
  PC/AMD); deko3d 1 commit (viewportFlipY, ja conhecido); SpartanPort +70: gravacao paralela por blocos implementada
  (19-20/11; 2 resolvers, blocos de 32 draws, trava de spin recursiva) e o conjunto do dia +7.2% na City of Olympia;
  docs/parallel_gpu.md com as medidas (referencia para o nosso item 3). renut-nx +148 / renut_nx_ultimate_base +30 /
  sa2-nx +100 (mesmo autor): RESOLUCAO DINAMICA nos renderizadores deko3d (Port 255, por modo; "resolve carry across
  dynamic-resolution steps") -> referencia para o nosso item 4; "command stage" do deko3d no nucleo 3 (envio dos
  comandos separado da gravacao; -5% por draw na thread de render, +2.8% fps) e depois compilacao no nucleo 2;
  indice do cache DKSH; micro-otimizacoes da thread de render (docs/render-thread-for-ports.md). Demais (bejeweled,
  katamari, mkdd, torchlight): nada do nosso interesse.
- Audio (perfil da luta, A185): brbDriver = 16.9% das amostras das threads do jogo; 63% codigo do jogo (mixagem),
  ~27% decodificacao ATRAC9 (RunImdctF32 8.6 -- ja vetorizada no log 212 --, Huffman 4.8+1.6+1.1, Unpack 2.0, ...)
  => teto ~2% de CPU. A190: InitDecoder do LibAtrac9 monta trig/shuffle/Huffman/curvas uma vez por processo (o jogo
  cria um decodificador por som; ~2% do brbDriver).
- A190 (`f8ca2e2d`): needs_integer_interpolation_fix = true no GlProfile (o passe do SpartanPort ja estava portado em
  interpolated_integer_pass.cpp, desligado desde o log 158 para nao invalidar o cache): trunc/floor/cvt de parametro
  interpolado no PS multiplicado por 1 + 2^-16 (Maxwell nao interpola tres valores iguais com exatidao; objetos
  instanciados piscando). Hash do tradutor 0x18da39f9f9fa9080 -> cache AOT regerado (gow3_preload, jogo inteiro +
  receitas proprias 1/3 + A175) em Games/arm64/aot/jogo_a190.
- Resolucao dinamica, referencia renut_nx_ultimate_base (surfaces.cpp NoteGpuFrameForDynamicResolution): media movel
  da GPU (6%/quadro), orcamento = max(alvo, tempo de CPU do quadro), desce p/ o maior degrau previsto (media x razao^2)
  que cabe (>= 5 s da ultima troca), sobe 1 degrau quando o proximo cabe com 1 ms de folga por 1 s; degraus de 36
  linhas; cada troca refaz os alvos.
- A191 (`cba52f2d`, mesmo hash do tradutor da A190): DynRes no gow3_render_dk.cpp: degraus de 36 linhas da escala fixa
  (405 a 0.375; nunca abaixo) ate 540 (dk_dinamica "min max"); orcamento max(33.3, quadro medio) - 1.5 ms; sobe com
  previsto <= orcamento - 1 por 1 s; desce >= 3 s apos troca; troca aplicada no BeginFrame (RemakeScaledTargets: alvos
  com escala != 1 refeitos no tamanho novo; blocos para g_dead_blocks). Live "dinamica 0|1"; overlay mostra "NNNp".
- Teste A191 na luta: a dinamica subiu a 540 no inicio e foi descendo; o overlay mostra "405" (a fonte nao tem 'p').
  PROBLEMA: imagem bem mais escura e blocos pretos na borda esquerda, e continua escuro de volta em 405: refazer TODOS
  os alvos escalados apagou alvos que o jogo desenha so de vez em quando (iluminacao acumulada etc.).
- A192 (`2b10a5bb`): Target::used_frame (GetTarget); um alvo mantem a escala com que foi feito (desenho e leitura ja usam
  t.scale); RemakeScaledTargets so refaz os usados nos ultimos 2 quadros. Overlay sem o 'p'.
- A191 log da luta: 405 -> 540 em ~4 s (GPU 28 -> 34 ms com +78% de pixels: custo por draw); depois 513 <-> 540 perto
  do limite de 30. A192 na luta: brilho normal antes; ligada, foi a 540 e o FPS caiu (16.6 a 540 contra 19.8 a 405,
  outra cena na captura): o orcamento = quadro se realimenta quando os pixels alongam o quadro. Desligada ao vivo.
- A193 (`f4301cea`): g_last_fence_wait_ms (espera da thread de GPU pela GPU no EndFrame) em media movel; desce 1 degrau
  com espera > 1.5 ms (ou GPU > orcamento + 6), >= 3 s da troca; sobe so com espera < 0.5 ms e previsao <= orcamento
  - 1 por 1 s. "resolucao dinamica" passa no filtro do live.txt.
- A192 na luta, dinamica ligada ao vivo: a tela piscou escuro ate ficar toda escura, depois "uma tela sobre a outra"
  em tom azulado (como os logs 94-96): alvos de escalas diferentes misturados na mesma passada (o renderizador assume
  uma escala unica; os persistentes ficam na antiga) e a cadeia de exposicao lendo errado. Log: 405->540 e de volta a
  405, desligada. DECISAO: resolucao dinamica abandonada por ora (codigo fica, desligado por padrao); exigiria escala
  por alvo em todo o renderizador + "carregar" o conteudo dos persistentes entre degraus (como o renut).
  Captura do usuario 2026112516021700.jpg no album da memoria interna (so pelo DBI MTP, "8: Album").
- Alternativa: resolucao FIXA maior (custo por draw: 405 -> 540 = GPU 28 -> 34 ms na luta). dk_scale 0.4417 (477 linhas,
  848x477) aplicado no SD (era 0.375) para um percurso completo com o limite de 30 fps; comparar com as sessoes A180/
  A190 em 405 (fracao de janelas a 29-30 fps, quedas, GPU por quadro); depois talvez 0.5 (540).
- PERCURSO A 477 LINHAS (dk_scale 0.4417, A192, limite 30, 29 min, 176 janelas): media 26.9 fps, mediana 28.1, 10%
  piores 21.6, >= 29 fps 42%, < 25 fps 26%, GPU media 33.6 ms. Em 405: A190 (12 min) 26.7 / 28.0 / 21.8 / 39% / 31% /
  31.6 ms; A180 (37 min) 26.7 / 28.2 / 20.2 / 43% / 26% / 33.1 ms. => 477 SEM custo mensuravel de FPS (+1-2 ms de GPU).
  19 capturas a cada 90 s em out/capturas/2026-11-25_percurso_477/. Rodada extra: receitas 4+5 -> 58 programas.
- PERCURSO A 540 LINHAS (dk_scale 0.5, A192, 26 min, 158 janelas): media 26.9, mediana 28.0, 10% piores 21.2, >= 29
  fps 41%, < 25 fps 26%, GPU media 33.7 ms; heap livre min 218 MB (477: 341; A180 em 405: 213). => 540 tambem SEM custo
  mensuravel. 18 capturas em out/capturas/2026-11-25_percurso_540/. receitas_proprias_6 = _5 (nada novo).
  Usuario: sobreposicao de musica no fim da luta com Poseidon. Log: POS90010L (loop) aberto, POS90010E (final) aberto
  ~90 linhas depois, o loop fechado so depois (16077/16166/16501): mesma sequencia no percurso a 477 (17180/17280/17638),
  sem relacao com a resolucao. O jogo mistura a musica ele mesmo (nos so temos sceAudioOut, hle_audio.c), entao o
  fade do loop e codigo do jogo; suspeitos: AJM/ATRAC9 (A190 mexeu no decinit, tabelas uma vez so) ou tempo/timer.
- 540 aprovado pelo usuario (960x540). O padrao da build ja e 0.5 (g_scale, sem dk_scale no SD); o 0.375 vinha so do
  dk_scale do SD dele. Sobreposicao da musica: primeira vez que ele percebe; fica em observacao.
- Analise do percurso 540 por janela de 10 s (NUCLEOS x FPS): a thread de GPU (a gravacao) fica em ~41% nas janelas a
  30 fps, ~52% a 25-29 e ~56% abaixo de 25 (so 5 de 41 janelas lentas com ela >= 80%); n0 (main, h0) 91-93% sempre;
  n2 (h2) sobe 74 -> 84% nas lentas. => gravacao paralela pouco ganharia no percurso; o limite e a CPU do jogo
  (main/workers) e, em ~1/3 das janelas lentas, a GPU.
- PERFIL DA CPU (percurso 540, perfil.txt do SD; out/perfil/2026-11-25_540/). Janelas lentas (3,9,34,39,49: 20-22 fps)
  contra rapidas (19-21,24,29,30,43: ~30), em % de um nucleo: main 61 vs 46, brbDriver (audio) 56 vs 31, WorkerThread0
  38 vs 26, WT1 14 vs 13, snd_stream_reader 11 vs 5; ATRAC9 dentro do brbDriver 15.1 vs 4.3 (RunImdctF32,
  ReadHuffmanValue, UnpackFrame); travas (svcArbitrateLock) 13 vs 11, TODAS na trava HLE global (hle_lock via
  x64_dispatch; main 3.7%); dispatch 7.5 vs 5.1. Ocioso ~33% dos 3 hosts nas lentas: limite de serializacao/espera,
  nao de vazao. Hipotese: brbDriver fixo no host 2 (pin desde o log 214) divide o host com os workers (mascara 5,
  A189); hosts cooperativos -> um surto de audio na luta segura os workers e o main espera.
  AJM decodifica sincrono dentro de sceAjmBatchStartBuffer (src/runtime_ajm.c), ja sem a trava HLE (s_pure).
  Proximo: A/B ao vivo na luta "pin brbDriver 1 | pin brbDriver 2" e "pin brbDriver -1 | pin brbDriver 2"; se o
  audio no host 2 pesar, ATRAC9 assincrono (BatchStart enfileira, BatchWait cede o host) numa thread auxiliar.
- A/B AO VIVO NA LUTA (A192, log out/backup_console/gow3_ab_brb.log; resultado do abcmd so sai no live.txt, entao
  contei as linhas "[A/B] modo 0" (30 quadros cada) por trecho de 6 s): "pin brbDriver 1 | 2" (t=110-178, luta):
  host 1 = 33 linhas em 36 s (~27.5 fps), host 2 = 27 (~22.5 fps): +22% com o audio FORA do host 2, mas com estalos
  (no host 1 a thread de GPU tira o nucleo 1; o brbDriver precisa de ~56% de um nucleo na luta e nao cabe la).
  "pin -1 | 2": 15 contra 14 linhas, a luta acabou no meio (inconclusivo). Restaurado pin 2.
- brbDriver na luta (janelas lentas): 55.9% de um nucleo = jogo (mixer, f_0x2a7840, f_0x2e56b0...) 32.8% + nosso
  23.1%, dos quais ATRAC9 ~17% (RunImdctF32 5.8 ja NEON, ReadHuffmanValue 2.4, UnpackFrame 1.5, at9_frame 1.3,
  Dequantize 1.1, DecodeHuffmanValues 1.0, PeekInt 1.0...). PROPOSTA A194: AJM assincrono (BatchStart enfileira os
  jobs numa thread auxiliar no nucleo 3 a 0x3A, acima das compilacoes 0x3B; BatchWait cede o host enquanto espera)
  para tirar ~17% do host 2 nas lutas; chave ao vivo para A/B.
- A194 (`db40216e`, instalada): (1) decodificacao de audio fora da thread do jogo: hle_thread.c generaliza o offload
  (OffloadQueue: a fila de IO e uma nova fila AJM), thread AJM no nucleo 3 a 0x3A (so no modo de 4 nucleos);
  src/runtime_ajm.c ganhou o gancho AJM_RUN_BATCH(fn, arg, jobs) (padrao: na hora), pcrt_ajm.c o liga a
  pcrt_ajm_offload: o brbDriver espera trocado para fora e o host 2 roda os workers. ajmasync N ao vivo (lotes com
  >= N jobs; 0 = como antes). Estatistica a cada 10 s no log e no live.txt: "[AUDIO] ajm ...: lotes/s, jobs/s,
  ms/s na thread do jogo, enviados/s, ms/s no nucleo 3, espera media/maior". Por que nao o brbDriver inteiro no
  nucleo 3: os hosts rodam o escalonador sob a trava HLE global; um host de prioridade baixa no nucleo do sistema
  preemptado com a trava parava os outros 3 (A184). A thread AJM nao toca a trava HLE durante o trabalho.
  (2) LibAtrac9: PeekInt/ReadInt/ReadSignedInt/ReadOffsetBinary/ReadHuffmanValue/SignExtend32/Max/Min/Clamp16
  inline nos headers (mesma semantica, incl. o PeekInt com sinal em 18-25 bits).
- A194 NA LUTA: ajmasync 1 desde o inicio (o usuario ouviu estalos). Estatistica: menu ~150 lotes/s, ~160 jobs/s,
  10 ms/s; luta ~170 lotes/s com 5500-8500 jobs/s (~50 vozes por lote), 280-380 ms/s no nucleo 3, espera media
  2-3.5 ms por lote, maior 0.5-1.7 s; audio vazio=590, intervalo max 548 ms. A/B "ajmasync 1 | 0": 25.99 vs 25.87 fps,
  389 vs 3 falhas de audio. No mesmo trecho, por lote: 0.9 ms na thread do jogo, 1.8 ms no nucleo 3 (o servico de
  audio do sistema e outras threads do sistema ficam no nucleo 3). => sem ganho de FPS e audio pior: a decodificacao
  ATRAC9 nao e o que segura os workers. O "+22%" do pin 1 (contagem grosseira) fica por confirmar com o abcmd
  (interrompido: o usuario fechou o jogo).
- A195 (`db2dc688`, instalada): ajmasync 0 por padrao (a fila AJM continua disponivel ao vivo); A195 tambem acorda
  todos os hosts e marca urgente o retorno de quem esperava uma chamada enviada (offload) com rt; LibAtrac9 inline mantido.
- A195 na luta, A/B exatos (abcmd): "pin brbDriver 1 | 2" = 26.33 vs 21.63 fps, 513 vs 34 falhas de audio (no host 1
  o audio quase nao roda: o ganho e em boa parte o trabalho de audio que deixou de ser feito); "urgent 0 | 1" =
  23.55 vs 24.65 (a preempcao urgente do audio ajuda; fica). ATENCAO: um abcmd interrompido deixa o live_cmd.txt no
  SD e ele roda na proxima abertura (aconteceu: o A/B do pin rodou no menu); limpar o live_cmd.txt depois.
- Musica duplicada (usuario, t~230 s): POS05001L (loop) NUNCA foi fechado nesta sessao; nos percursos 477/540 ele
  fecha antes de abrir o POS05007I. Coincidiu com o A/B do pin (audio faminto no host 1): provavelmente o teste.
  O caso do fim do Poseidon (540) era outro (o loop fechou). Risco conhecido: TSO x86 vs ARM em filas sem trava do
  jogo. Observar em jogo normal.
- Mixer do jogo (f_0x2a7840, 250 instrucoes): traducao ja vetorizada (14 ops NEON de float, 3 escalares); o custo do
  brbDriver no jogo (~33% de um nucleo) e espalhado em muitas funcoes: sem ganho facil.
- Quadro da luta: workers so tem o host 2 (dividido com o brbDriver ~56%) e sobras do host 0 (main); o host 1 fica
  de fora (a thread de GPU, ~50-57% do nucleo 1, preempta um worker com item na mao). Proposta: cortar o custo da
  gravacao na thread de GPU (codigo nosso) para abrir espaco no nucleo 1 (para o audio ou workers).
- PERFIL DA THREAD DE GPU (A195, out/perfil/2026-11-25_a195, perfil_gpu.py): ~55% ativa; submit 21.4 ms/frame
  (fases: vertices 5.7, programa 4.4, texturas 3.9, buffers 3.4, estado/alvos/chamada ~2.7); grupos: memmove/memset
  4.6% (Upload 2.8, SetStageUbo 0.9), hashtables 3.4% (BindStageTextures 1.0, CachedRangeFor 0.7, GetTarget 0.5,
  ObjectBox 0.45, BindVertexInputs 0.44), TLS/mutex 2.5% (gow3_guest_readable 0.7, SetContextForDebug do deko3d
  de debug 0.3), GuestReadable 1.3%, fsFileWrite 0.7% (fps.csv com fflush a cada 1 s na thread de GPU!).
- A196 (`0c8b9ae0`): (1) -ldeko3d (release) no lugar de -ldeko3dd (DKDEBUG=1 no Makefile + -DGOW3_DKDEBUG no CMake do gpulib
  voltam ao debug; gow3_dk_ext.cpp so define DEBUG com GOW3_DKDEBUG); (2) fps.csv com fflush a cada 30 linhas;
  (3) xv_cvt_f2i32/f2i64 (x64simd.h): fcvtzs/fcvtns direto, caminho exato so com INT_MAX saturado ou NaN (578
  locais no codigo do jogo; testado em ARM64/qemu: 40 milhoes de casos, 0 diferencas); (4) gow3_guest_readable
  com cache compartilhado por contador de sequencia em vez de __thread (-mtp=soft: cada acesso TLS e uma chamada).
- A196 na vista de Hades (540): 19.1 fps estaveis, submit 43.5 ms + present 9.1, esperando o jogo 0, thread de GPU
  82% do nucleo 1 (o gargalo); fases: vertices 13.6, programa 8.7, texturas 7.4, buffers 5.6 ms. Perfil (out/perfil/
  2026-11-25_a196_hades): gow3_dk_draw 10.9%, hashtables 6.8% (CachedRangeFor 2.8 apesar da frente de 8192,
  BindStageTextures 1.5, ObjectBox 1.2, GetTarget 0.7), memmove/memset 7.2% (Upload 4.8, SetStageUbo 1.5),
  guest_readable 3.9% (BindVertexInputs 1.8, BindStageBuffers 0.7), SampleSum 3.9%, SrtWalkerRun 3.1%.
- A197 (`fae8f586`): frentes diretas maiores (faixas 13->16 bits, texturas 12->15, alvos 11->13); ObjectBox com frente
  direta (geracao no clear) e sem GuestReadable quando a caixa foi conferida ha < 8 quadros; gow3_guest_readable
  com caminho proprio da thread de GPU (reconhecida pela pilha: janela de 4 MB a partir do gpu_main), cache sem
  barreiras com o ultimo acerto primeiro. Medir na mesma vista de Hades contra a A196.
- A197 na mesma vista de Hades: 19.2 fps (A196 19.1), submit 41.6 ms (43.5: -4.4%), thread de GPU 79% (82%),
  present 10.6 (9.1). "flush 0" (GPU pura): 50.2-51.7 ms/quadro, ~2500 draws, ~20 us/draw => a vista de Hades em 540
  e limitada pela GPU (~44 ms em 405): ali o 540 custa ~2 fps.
- A/B na luta (A197): "hosts WorkerThread 7;gpuprio 45 | hosts WorkerThread 5;gpuprio 43" = 18.35 vs 23.48 fps:
  a thread de GPU abaixo dos hosts atrasa o quadro mais do que os workers ganham. Fica como esta.
- Luta, main+workers (perfil 540): codigo do jogo 105.8% de um nucleo, nosso 14.4% (trava HLE 5.1, dispatch 4.0,
  memmove 0.9, sin/cos 0.8). PCs mais quentes do jogo (A196, Hades): lacos de espera com movmskps (f_0x20e910,
  f_0x2e2690), laco de bits (f_0x2050d0), lista encadeada (f_0x1e85d0, latencia de memoria), f_0x1e3840 (giro).
  movmskps: 456 locais (extrai lane por lane; NEON faria em 3), mas os quentes sao lacos de espera: sem ganho.
  Ocioso ~1/3 dos hosts nas lutas lentas + main 91-93% no nucleo 0 => o caminho critico e a parte serial da main.
- A198 (`91de92d8`): (1) perfil_main_pilhas.txt: pilhas da main (PC, LR + 6 retornos pela cadeia de frames na pilha do
  host, hle_host_stack_range) a cada amostra do perfilador; (2) switch/source/cheat.c, so para testes locais:
  "busca f32|i32 <min> <max>" (varre os chunks ja mapeados das reservas sob demanda), "busca menor|maior|igual|
  mudou|faixa|lista|fim", "trava <0xaddr> f32|i32 <v>" (escrito 100x/s pelo perfilador; so em memoria que o jogo
  escreveu), "trava 0". Ideia do usuario: vida infinita + luta inicial sem atacar = carga constante para medir.
- A199 (`3e91921a`, instalada): vida infinita para testes (ideia do usuario), do GOW3rehooked (InfiniteHealth, cheat
  GoldHEN do Celogamez): em 0x503fe o jogo grava a vida do personagem (vmovss [r13+0x1cc], xmm0; maximo em +0x1d0;
  byte +0x298 == 0 = jogador). Patch no C promovido (game_002.c) com g_cheat_health; live_cmd "vidainf 1|0".
  Anotado em scripts/game_patches.py para uma regeneracao. A busca/trava (cheat.c) fica como reserva.
- A199 na luta inicial: vidainf 1 funcionou (vida do jogador cheia). Usuario: o FPS cai quando ele ATACA, entao a vida
  dos inimigos tambem deve ficar infinita. perfil_main_pilhas da A199 so pegou ~20 amostras por janela: a main roda
  na pilha do proprio host (thread inicial), nao numa de corrotina.
- A200 (`6cdcee33`): vidainf N com bits (1 jogador, 2 os demais, 3 todos; o byte +0x298 separa); as pilhas da main
  com os limites da regiao de memoria do proprio sp (svcQueryMemory).
- A200 na luta inicial com vidainf 3 (usuario atacando): perfil da main (out/perfil/2026-11-25_a200_luta, 8046
  amostras com pilha): arvore f_0x1ea670 (43.6%) -> f_0x1b9240 (23.6%; string "EffectTrigger") -> f_0x1c3470 (16.4%)
  ...; f_0x1c5920/f_0x1c6410/f_0x1c6010 (~10%) -> f_0x197680 ("DrawSprite", "GetGlowball"); f_0x1b01e0 (sombras)
  -> f_0x1a5e30 (espera dos jobs, 3%). Tempo proprio espalhado: maior folha f_0x202e10 3.8%; nosso: trava HLE 3.7%
  (quase toda de f_0x1a5d00 -> sceKernelSignalSema, os jobs dos workers), dispatch ~3.5%. Sem ponto quente unico.
- AUTOMACAO: o sys-botbase aperta botoes no jogo (controle virtual; "click Y" = Quadrado). tools/bench_luta.py
  <segundos> [--ab "A | B"] [--sem-vida]: vidainf 3, combo Y/X com o analogico de vez em quando, FPS do live.txt
  (so janelas depois do inicio), A/B pelo abcmd no mesmo trecho; no fim vidainf 0. 1a rodada (60 s): ~26.7 fps.
- MEDICAO DO CUSTO DE CHAMADA (A200, luta, main+workers+audio, PCs -> linhas pelo addr2line): trabalho 56.3%,
  xv_ld/xv_st 16.2%, contexto vetorial (xv_ctx_ld/st) 7.8%, giro 6.7%, linhas de call (salva/recarrega) 6.6%,
  prologo 3.0%. Estatico: 31823 calls com salvamento; 44% das gravacoes antes e 43% das recargas depois sao de
  rbx/rbp/r12-r15 (preservados pela convencao); retornos: 77% das gravacoes GPR e 63% das vetoriais sao inuteis
  (so rax/rdx/rsp/xmm0-1 importam). Sem troca de contexto no jogo (nenhuma funcao grava rsp com os preservados
  fora da pilha) nem setjmp/longjmp/unwind importados.
- A201 (`3275270e`): scripts/abi_calls.py (depois do promote_regs/direct_calls) aplica a convencao System V: antes do call nao
  grava rbx/rbp/r12-r15 nem xmm8-15; depois nao recarrega rbx/rbp/r12-r15; nos retornos so rax/rdx/rsp/xmm0-1.
  __stack_chk_fail (thunk 0x2e9cd0, 1307 chamadas frias) fica com o salvamento completo (o tratador desempilha
  pelo ctx->rbp). Aplicado: 30532 calls, -165815 gravacoes, -160635 recargas, -14103 vetoriais; 16904 retornos,
  -135855 gravacoes, -17459 vetoriais. Backup dos fontes em <disco de trabalho>/arm64/backup_game_a200/.
  CUIDADO (de novo): "pkill -f <padrao>" com o padrao na propria linha de comando mata o shell (exit 144).
- A201 (3275270e) NAO ABRIU (A201c = 3b8b2d99, instalada): crash ~5 s depois (log out/backup_console/gow3_a201_falha.log): pc f_0x1e93a0+0x274,
  far=0x63f, guest rbx=0x63f. f_0x1e93a0 NAO e promovida (le ctx->rbx depois de chamar f_0x18dab0); f_0x18dab0
  (promovida) tem 3 pontos de giro cujo spill completo gravava o rbx temporario no contexto, e o retorno podado nao
  regravava o original. Correcoes (A201c): giros sem salvar/recarregar rbx/rbp/r12-r15; chamadas de cauda com o
  spill completo (o alvo pode ser um pedaco de funcao separado pelo recompilador); funcoes que ainda gravam
  preservados (x64_unimpl, __stack_chk_fail) OU que sao alvo de chamada de cauda (743) regravam os preservados no
  retorno (2741 funcoes). Invariante: uma funcao deixa rbx/rbp/r12-r15 no contexto como os encontrou.
- A201c na sessao do usuario (~9 min): sem nenhum erro. Usuario: no Monte Olimpo, a cena curta em que o Hades aparece
  e some gera 6 SH que nunca carregam a tempo (antigo). Log: programas 658/661/662 prontos em 1.4/5.6/9.7 s (UAM
  1-4 s na fila do nucleo 3). E receitas_proprias.tsv sem linha nova desde a A192 (540: 9 traduzidos, 0 receitas;
  A201c: 7 e 0): a receita so era gravada no primeiro draw DEPOIS de compilado; um programa de cena curta nao e
  desenhado de novo => nunca vai para o cache extra => SH em toda jogada.
- A202 (`db567440`): LogOwnRecipe logo depois da traducao (TranslateJob, com o job.regs do draw que pediu; e nos
  dois caminhos na thread de GPU), com trava (duas threads) e ingredients_logged checado dentro.
- Bench A201c (120 s, vidainf 3, t=40-130): 26-27 fps ate t=60, depois 18-22 (a luta pesa mais: inimigos imortais
  se acumulam). Usuario viu 2 quedas a 5-7 fps: travadas de 825/844/1004 ms nos quadros ~1200/2400/3000 = o quadro
  medido draw a draw a cada 600 (g_auto_stamp: um relatorio de contador por draw serializa a GPU). Existia desde a
  sessao ~149 (travada a cada ~25 s em todas as sessoes). A202: desligado por padrao (dk_quadro_medido ou live_cmd
  "quadromedido 1"). Para comparar com a A200 no bench, ligar "quadromedido 1" na A202.
- BENCH A200 x A201c (mesmo save, bench_luta 120 s logo no inicio da luta, ambos com o quadro medido a cada 600):
  inicio (t=40-60) A200 27.1/26.4/27.9, A201c 26.2/27.5/26.7; FASE PESADA (t=70-150) A200 media 17.9 (16.4-20.7),
  A201c 19.8 (18.3-22.6) => +10.7% com a convencao de chamada. A202 (db567440) instalada.
- Sessao A202 (~20 min, sem erro): 63 receitas proprias gravadas (antes 0). Rodada extra 6: receitas 4+8 (129
  linhas) -> 121 programas, 127 modulos novos; instalada (extra_6). O disco Games estava desmontado
  (udisksctl mount -b /dev/sdb1).
- Musica sobreposta no fim (A202, jogo normal): o loop POS40001L nunca foi fechado (3 loops abertos: POS40001L,
  POS60001L, POS80002L); nos percursos 477/540 ele fecha antes. No 540 (o relato do fim do Poseidon) o POS80005L
  ficou aberto alem do normal. 3 casos: o "parar musica" do jogo se perde as vezes. Suspeitas: corrida no sistema
  de som do jogo exposta pelo ARM (ordem de memoria fraca) ou espera/sinal perdido nas nossas primitivas HLE.
- A203 (`3d3a6ba3`): "pre-compilar no console": o registro de um programa ia para o tcache_r2.bin so no primeiro
  draw depois de compilado (programa de cena curta nunca salvo, traduzido de novo a cada jogada). g_open_jobs +
  SaveFinishedJobs() no BeginFrame: grava assim que o job termina (mesma condicao de spec do Settled);
  DkProgram::saved_job evita registro duplo.
- A203 no Olimpo: os 6 SH continuam (programas 354-359 criados juntos no quadro 9363): as chaves ja estavam no extra_6,
  mas o draw pediu outras VARIANTES (descritores diferentes da receita). Receitas da sessao (_9, variantes) -> extra_7
  (129 programas), instalado. Pode levar mais uma passagem.
- A204 (`8b41ad26`, instalada): PRE-COMPILACAO NO CONSOLE (v1, teste de 2000 programas). tools/aot/aot_main.cpp com
  GOW3_AOT_CONSOLE: AesCodeHash em ARM (AESE+AESMC+EOR = AESENC; igual ao AES-NI em 541 entradas), Map() le o WAD
  inteiro e UnmapWad libera depois da varredura (maior WAD 455 MB), FindShader le so o trecho do shader (anel de 4),
  ConsolePreload: varredura (reaproveita work/hashmap.tsv + pairs.tsv), receitas, Validate/gerar no processo com max,
  JoinParts -> sdmc:/switch/gow3/precompilado. Compilado no gpulib (GOW3_AOT_CONSOLE; tools/aot/include_console so com
  gow3_aot.h/xxhash.h, sem os overrides de host); o bloco Gow3Aot* do render_dk liga tambem no console. Menu: [Y]
  pre-compilar, inicio automatico 10 s. recipes-hash2-aes.bin enviado ao SD. Hash do tradutor inalterado.
- TESTE A204 NO CONSOLE (2000 programas): varredura 284 s (408 WADs, 135996 shaders, 28231 pares; hashmap.tsv IDENTICO
  ao do PC, AES em ARM incluso), 55088 programas no total; 2000 traduzidos+compilados em ~560 s (~0.28 s cada, uma
  thread) -> 1966 programas, 510 modulos, 17 MB. Contra a ferramenta ARM do PC (qemu, mesmas linhas): hashes de
  modulo 1966/1966 iguais, modulos 510/510 no conjunto do PC; registros so diferem em bytes de padding (TKey e afins).
  O PC com mmap fez 1993: 27 a menos no console = BUG da leitura do console (anel de 4: um VS achado no anel e o PS
  lido por cima dele antes da copia). Reproduzido no PC com -DGOW3_AOT_CONSOLE_IO (1966, igual ao console).
- A205 (`37f97684`): anel corrigido (o ultimo buffer entregue nunca e o proximo escrito); UAM e gravacao numa thread
  no nucleo 1 (Generated::StartAsync, fila de 16; gow3_sys_pin_current_thread no gow3_dk_sys.cpp: o <switch.h>
  conflita com o u128 do shadPS4); memoria de cada programa liberada (g_blocks; AOT_KEEP_BLOCKS mantem); blocos de
  2500 com marca "feito" (retoma); jogo inteiro e instalacao no lugar do cache (antigos .antigo). Menu [Y] = jogo
  inteiro. build.sh aceita AOT_DEFS; AesEnc etc. com target("+crypto") (toolchain Linux sem crypto por padrao).
- Validacao no PC (ARM/qemu, mesmas 2000 linhas): IO do console corrigido + UAM assincrono + memoria liberada = 1993
  programas, 514 modulos, todas as chaves e hashes de modulo iguais aos do mmap+sincrono+memoria mantida. UAM ~17% do
  tempo (qemu): o jogo inteiro no console deve levar ~3 h. A205 instalada.
- OTIMIZACAO DA PRE-COMPILACAO (pedido: 3 h e muito; GPU nao ajuda, compilador e CPU). Perfil por amostras de pilha
  (gdb no gow3_aot x86, sem perf no host): PrepareProgram 78% (SPIRV-Cross compile 37%, TranslateProgram 19%,
  ConvertToUbo+Residues ~14%), UAM 17%, malloc ~14%. 1966 programas -> 510 modulos: ~75% das traducoes repetem GLSL.
- A206 (`47830a93`, instalada): gow3_glsl_cache.cpp: o GLSL de um estagio (e slots/saidas/unidades) lembrado pelo SPIR-V + prefixo
  + unidades + bindings + contagens (LRU 128); chamado em TranslateStage entre marcadores /* GOW3_HASH_IGNORE_BEGIN/END */
  que o translator_hash.cmake agora retira (o arquivo sem os blocos e byte a byte o original: HASH INALTERADO
  0x18da39f9f9fa9080, caches instalados continuam validos). ConvertToUboCached (render_dk, fora do hash): LRU 64 pelo
  GLSL + mascara. PC x86, 3000 programas: 63.9 s -> 40.1 s (GLSL) -> 38.2 s (+UBO), saida identica (chaves, modulos,
  tamanhos). Traducao ~20 s e UAM ~18 s: no console em paralelo -> jogo inteiro estimado em ~1.5 h.
  GOW3_SEM_CACHE_GLSL=1 desliga (comparacao). gpulib precisa de "cmake ." quando entra arquivo novo (GLOB).
  CUIDADO 3a vez: "pkill -f <padrao>" com o padrao na propria linha mata o shell; usar kill <pid>.
- A206 no console: "travou tudo" no [2/4]: log ate "lendo as receitas", lines.tsv truncado (29.8 de 31.7 MB), nenhum
  relatorio de crash novo. Causa provavel: a lista (55 mil linhas, 31 MB) gravada linha a linha no buffer padrao
  pequeno do stdio (dezenas de milhares de gravacoes no SD: minutos) com a tela parada e sem appletMainLoop: o HOME
  nao respondia, parecia o console travado; interrompido no meio.
- A207 (`1dffa209`, instalada): OpenBig (setvbuf 1 MB) nos arquivos grandes (lines, hashmap, pairs, saidas do
  Generated e do JoinParts); lines.tsv reaproveitado quando completo (marca lines.feito com a contagem); g_keepalive
  (main.c precompile_keepalive: appletMainLoop, [+], linha de progresso) nas receitas, na gravacao, na contagem e
  no JoinParts.
- A207 no console: 0.37-0.48 s por programa (pior que a A204 de uma thread, ~0.23): suspeita = a trava unica do malloc
  do newlib disputada pela traducao e pelo UAM (ambos alocam sem parar; contencao = svcArbitrateLock). [+] demorava
  (checado a cada 10 programas) e o bloco de 2500 nao chegava a "feito" (1438 programas perdidos).
- A208 (`cdcc3cd0`, instalada): UAM na mesma thread (paralelo so com sdmc:/switch/gow3/precompilar_paralelo); blocos
  de 500; g_progress a cada programa com a tela redesenhada 2x/s.
- LICENCAS/DEPENDENCIAS (pergunta do usuario): o projeto e GPL-2.0; usamos o livro recipes-hash2-aes.bin (dados do
  GOW3rehooked, GPL-2.0+, baixado pelo usuario) e codigo adaptado deles (AES PieceHash, formato G3RP, layout do
  cabecalho Gnmx) so para ler esse livro; xxHash BSD-2. Independencia: livro proprio (formato receitas_proprias, hash
  FNV nosso) de uma jogada completa gravando a receita de todo programa usado; decisao do usuario sobre distribuir
  (e derivado do jogo: por padrao fica local).
- A208 no console (uma thread, UAM junto): 0.17-0.18 s por programa; bloco de 500 em ~1.2 min; UAM 163 s de 360 s
  (~45%). Faltavam ~156 min. "Cache GCN->SPIR-V" descartado: os ponteiros das tabelas de descritores (enderecos
  proprios de cada programa) entram nos dados do tradutor; separar endereco de conteudo e arriscado.
- A209 (`e1b613ca`, instalada; dk_receitas_todas criado no SD): LogBookRecipe grava a receita de TODO programa
  desenhado (do cache tambem) em livro_proprio.tsv, uma vez por (VS, PS, alvos, rect, spec); as chaves ja gravadas
  sao lidas no inicio. Base do livro proprio (independente do GOW3rehooked).
- A210 (`6ee411de`): switch/source/precomp/rpmalloc_nx.cpp (rpmalloc do Tracy, dominio publico, namespace gow3rp,
  mapeamento por __real_memalign em spans de 64 KiB) + alloc_wrap.cpp (--wrap de malloc/free/calloc/realloc/memalign/
  aligned_alloc/posix_memalign; cabecalho de 16 bytes com marca derivada do endereco: free distingue os blocos; ligado
  so durante a pre-compilacao: gow3_rp_enable).
- A211 (`d47b3028`, instalada): pre-compilacao em 3 threads (nucleos 0-2, pthread de 4 MB, cada uma pega o proximo bloco; a
  thread principal so cuida da tela/[+]): blocos por FAIXA DE BYTES do lines.tsv (contagem com o deslocamento de cada
  programa; antes cada bloco relia e pulava as 55 mil linhas); LoadRecipes uma vez (antes recarregava e DUPLICAVA os
  fetch shaders a cada bloco); estado da ferramenta por thread (g_blocks, anel de shaders, WAD aberto, buffer de linha);
  UAM sob g_uam_lock no Gow3AotCompile; mensagens da ferramenta em work/saida.txt; sdmc:/switch/gow3/
  precompilar_threads = numero de threads. Teste no PC (x86, driver do console): 3000 programas, 1 thread 45.9 s, 3
  threads 25.1 s, saida identica a referencia (chaves, modulos, tamanhos).
- A211 no console: crash logo depois do [1/4], em _free_r do newlib: o setvbuf do OpenBig pega o buffer com malloc
  (o nosso, rpmalloc) e o fclose devolve com _free_r (interno, sem o wrap). A211b (`f938ee2f`, instalada): --wrap de
  _free_r e _realloc_r (reconhecem os blocos do rpmalloc pela marca; o resto segue para o newlib).
- A211b NO CONSOLE: 8400 programas, 0.05 s por programa, faltando ~36 min (jogo inteiro ~45 min; era 6 h na A207,
  2.6 h na A208); heap livre 2706 MB (3000 no inicio: acompanhar se cai sem parar).
- A211b no console: 101 de 111 blocos feitos (~50700 programas, 0.04 s cada), depois crash em _free_r com texto TSV nos
  registradores (heap corrompido). ThreadSanitizer no PC (ferramenta x86 -fsanitize=thread, driver do console, 3
  threads, rodando no container gcc:15 por causa da libtsan): o Validate reescrevia a cada bloco g_wad_dir
  (std::string global) e recarregava g_where/g_fnv_to_aes com as outras threads usando = a corrupcao. Restam so
  contadores de estatistica (g_walker_plan_runs, g_spec_misses, SubTimer, g_recipe) e g_flat_done (escrito quando
  thread_self == g_gpu_thread_self, os dois 0 antes do renderizador).
- A211c (`6e9dfe71`, instalada): Validate so carrega WADs/hashmap se g_where estiver vazio; g_flat_done so com a
  thread de GPU de verdade. Os blocos 0-100 (feitos) ficam; [Y] faz os 10 restantes, junta e instala.
- PRE-COMPILACAO COMPLETA NO CONSOLE (A211c): 10 blocos finais em 4.7 min; total 53855 programas, 12695 modulos, 451
  MB, instalado (antigos .antigo). Contra o cache do PC (x86, jogo_a190): mesma versao 042f022f6380d729; chaves
  21063, todas no PC (o PC tem 146 a mais: as receitas proprias, que o cache extra cobre); modulos 80% iguais ao x86
  (o do console e o exato do ARM). Total estimado do zero: ~45-50 min.
- A212 (`763e6d62`, instalada): fim da pre-compilacao bem-sucedida -> envSetNextLoad(o proprio NRO, "--jogo") em 5 s
  ([+] sai ao Homebrew Menu); com "--jogo" o menu inicia o jogo na hora. Sem suporte do loader a next-load: pede para
  abrir de novo.
- Primeira sessao de jogo desde a A203 (A204-A212 so pre-compilacao), ja com o cache do console: crash ~segundos no
  menu, pc em ConsoleSwRenderer_drawChar (far 0): um printf no stdout depois do consoleExit (o console de texto
  fechado). stderr ja ia para stderr.log; stdout nao. Candidatos: printf da UAM/mesa (~160) numa compilacao.
- A212b (`39e3444e`, instalada): stdout -> sdmc:/switch/gow3/stdout.log (linha a linha) logo apos o consoleExit.
- A212b no jogo (cache do console): abriu normal; stdout.log so com "Shader: interpolated integer fix" (shadPS4; era
  esse printf o crash da A212). Mas +16 SH ao abrir e muitos no jogo: 63 traduzidos nos primeiros 213 programas (A203
  com o cache do PC: 0 em 350). Causa: o cache do PC = jogo + A175 exata (ingredientes.tsv) + receitas proprias; a
  pre-compilacao do console so usava as receitas do GOW3rehooked (37 das ultimas 60 traduzidas estavam so no do PC;
  19 com chave no console mas sem a variante). E o extra (tcache_aot_extra/dksh_extra) tinha so os modulos que
  faltavam no pacote x86 do PC: com o pacote do console (20% dos modulos com outro hash) ficou com referencias orfas.
- A213 (`aa1a9dd8`): ConsolePreload le tambem receitas_proprias.tsv, receitas_proprias_antigas.tsv (rodadas 1-9 +
  receitas_45/48/49/todas do PC, 106 linhas, posto no SD), livro_proprio.tsv e ingredientes.tsv (OwnRecipeLines: so
  linhas inteiras, so chave+spec novas) em work/proprias.tsv; blocos proprios (proprias_N) refeitos a cada rodada,
  depois dos 111 principais (que continuam valendo). Instalar move o extra para .antigo. Teste no PC (x86, blocos
  principais marcados): 1253 programas a mais, 30 s; chaves do PC+extra fora do novo cache: 0. paralelo aceita a
  pasta de instalacao em argv[6].
- A213 no console: 3 blocos proprios (1253 programas) em 2.7 min com juntar; instalado: 54239 programas, 13043
  modulos, 455 MB (extra e pacote antigos em .antigo). Depois, crash no hbloader do forwarder do Sphaira (variante
  "hbc" do nx-hbloader, ITotalJustice): Result 0xD401 (InvalidMemoryState) via diagAbortWithResult cru = selfExit()
  (sair do aplicativo: quando o NRO sai sem next-load, ou quando fsFsOpenFile do proximo NRO falha). O relancamento
  da A212 (envSetNextLoad do proprio NRO) deixa a 1a instancia com threads vivas (escritor do log) e mapeamentos
  (autoteste do lazy_mem: alias de 2 MB na regiao de pilha + 4 MB de code memory) dentro do heap que o hbl entrega a
  2a; a 2a nao chegou a abrir o gow3.log.
- A214 (`032adca6`, instalada): sem relancamento: o jogo comeca no mesmo processo depois da pre-compilacao (5 s, [+]
  sai). rpmalloc sem caches de span (thread e global) e span_map_count 1: span vazio volta ao newlib na hora (memoria
  para o jogo). Log: "[PRECOMPILAR] heap livre: X MB antes, Y MB depois".
- A215 (`9c1bc41a`): MENU DE CONFIGURACOES NO JOGO (estilo asura-nx). + e - juntos abrem (hle_pad.c: + ou - sozinho fica
  150 ms escondido do jogo; se o outro vem, e do menu e o jogo nao ve nenhum, senao o toque segue atrasado). O jogo le
  controle neutro enquanto aberto. Abas (L/R): Video (resolucao 405/477/540/720 ao reiniciar; FPS 30/60/sem limite =
  intervalo de troca 0), Clock (voltar ao padrao 1785/768/1600; CPU/GPU/memoria em listas com valores de overclock,
  nx_clock_set_mhz escolhe a maior taxa permitida <= pedido e o menu mostra a em uso), Overlay (FPS e SH separados),
  Jogo (pular cutscenes, vida infinita off/jogador/todos), Sistema (diagnostico: copia o gow3.log para
  diagnostico/diag_<data>.log; tudo ao padrao). Grava sdmc:/switch/gow3/gow3_nx.ini (settings.c; chave ausente usa os
  arquivos antigos dk_scale, dk_fps_cap, cpu/gpu/mem_mhz, no_fps, skip_cutscenes). Painel 760x450 com a fonte do
  sistema (ui_choice.c compartilha draw_text/fill_rect com trava da fonte); DrawPanelOverlay generico no renderizador.
- A214 no console ([Y]): pre-compilacao 7.5 min (0.35 s/programa nos blocos proprios contra 0.10: rpmalloc sem cache
  de thread), heap livre 3090 -> 2893 MB, jogo iniciou no mesmo processo, mas "ERRO NA GPU (fila em erro) no present,
  frame 4" (nunca visto antes em nenhum log). Primeira partida com o cache que tem os blocos proprios. Indice do
  pacote coerente (12695 modulos em comum com a A211c, mesmos tamanhos; sem sobreposicao). Suspeita: o jogo no mesmo
  processo. Teste: abrir normal (sem [Y]).
- A216 (`d549a31e`, instalada): A215 (menu) + rpmalloc com cache por thread de novo (global desligado) e
  gow3_rp_thread_done() (rpmalloc_thread_finalize(1): o cache vai direto ao newlib) no fim de cada thread da
  pre-compilacao e na principal.
- A216 [Y]: pre-compilacao de volta a 2.7 min (0.10 s/programa), heap 3088 -> 2925 MB; mesmo "ERRO NA GPU (fila em
  erro) no present, frame 4" no jogo iniciado no mesmo processo. [CONFIG] lido (skip_cutscenes=1 vindo do arquivo
  antigo). g_pack_bin/indice reabertos do zero no jogo (OpenModulePack so com g_pack_bin nulo): nao e o indice
  velho. Falta o teste de abrir normal; dk_debug posto no SD para nomear o ultimo draw (tirar depois).
- A216 abrindo NORMAL (sem [Y]) tambem: ERRO NA GPU logo no draw 1 do frame 2 (dk_debug: programa 1, a tela de
  abertura, rect list, do tcache_r2). => nao e o jogo no mesmo processo, e o cache. Programa 1: registros 0/2/68 do
  tcache_r2 (os mesmos da A212b), VS a83907f3 e GS d1e7a143 como arquivos soltos em dksh/ (DKSH validos), PS
  042d83d0 do pacote (mesmo tamanho e mesma parte de origem que na A211c). Teste: tcache_r2.bin vazio (copia em
  out/precompilado_a214/tcache_r2_backup.bin).
- tcache_r2 vazio: o jogo ABRIU (os registros antigos do tcache_r2 eram o problema com o pacote novo; o porque exato
  ficou aberto: os 3 modulos do programa 1 sao os mesmos da A212b). Menu a 15 fps = dk_debug (GPU 51.7 ms: espera por
  draw). Abrir o menu (+ e -) fechou o jogo: crash em FreeType gray_convert_glyph com far == sp = estouro da pilha
  da thread do controle (0x4000), onde o menu roda.
- A217 (`d97bc7a5`, instalada): pilha da thread do controle 128 KiB; FlagFile: arquivo comecando com '0' = desligado
  (dk_debug posto em "0" pelo sys-botbase, que nao apaga); instalar a pre-compilacao move tcache_r2/tcache/
  tcache_vsnp/tcache_vsnp_wqm para .antigo (o cache proprio recomeca junto com o pacote novo).
- A217 abrindo normal: ERRO NA GPU no frame 4 de novo, agora com o tcache_r2 que a propria partida anterior gravou.
  CAUSA ACHADA: SaveFinishedJobs (A203, gravar o registro quando o job termina, sem esperar o draw) chama
  SaveCachedProgram ANTES do Finish, que e quem marca p.has[]: o registro saia com has = {0,0,0}. Na partida
  seguinte TryCachedProgram nao carrega modulo nenhum ("if (!has[st]) continue"), da o programa como pronto e o draw
  vai sem shaders = falha da GPU. Backup do tcache_r2 antigo: 53 de 136 registros com has (0,0,0), entre eles o 68
  do programa 1 (o 0 e o 2 tinham VS/GS so como arquivo solto, que o pacote "do PC" nao procura); o recriado: o 1o
  registro do programa 1 com (0,0,0). (Explica tambem o programa 1 "do cache" sem os modulos no pacote.) Bug desde a
  A203; a A212b passou porque o registro com defeito ainda nao estava na frente.
- A218 (`d2a27d2f`, instalada): SaveCachedProgram grava has[s] = p.has[s] || job.dksh[s] nao vazio (e nada sem
  estagio); TryCachedProgram ignora registros sem estagio (os ja gravados; contador "registros vazios ignorados" na
  linha do cache). Versao do cache igual (cache AOT continua valido).
- A218 no jogo: abriu normal; MENU FUNCIONOU (aberto/fechado varias vezes; fpscap 30/60/sem limite aplicados na
  hora; clocks; gow3_nx.ini gravado: hoje fps_cap=60, infinite_health=1). Sessao: 578 programas, 550 do cache, 28
  traduzidos, 3 registros vazios ignorados, 904 registros AOT lidos.
- SH DO HADES NO OLIMPO (programas 396-398, POS200/R_POSHADES00): pedidos uma unica vez (frame 12810) e prontos 26 s
  depois (fila de compilacao; traducao+UAM 2-5 s cada). As CHAVES estao no cache AOT, mas com outra spec; a spec
  desses pares muda a cada sessao (2d019f54/7b5130ab: e8197b51/eb986fbb nas rodadas 8-9; c1a4109e/e3b021c2/
  ca8a5ee2 agora). Diferenca nas linhas de receita: PSSMP (S# com floats soltos: 3ea171e4..., 3f800000...), FETCH
  (V# com stride 15373/16126), VSBUF/PSBUF zerados numa e preenchidos noutra = o jogo deixa LIXO nos slots que o
  material nao usa, e a especializacao (Gow3Common::Specialization: formato/stride de cada buffer, view type/inteiro
  de cada imagem, modos de cada S# (A176), formato de cada atributo; + mascara de UBO pelo tamanho) mistura esse lixo.
  Das 41 receitas novas: 30 com a chave no cache e spec diferente, 11 pares ausentes.
- PROPOSTA: descritor invalido (T# sem tipo/endereco, V# com base/registros/stride 0 ou absurdo, S# de imagem
  invalida) lido como um descritor nulo canonico NO TRADUTOR (spec e GLSL iguais), nao so na spec (senao dois GLSL
  com a mesma spec = o bug da A176). Muda o hash do tradutor -> pre-compilar de novo (~45-50 min).
- SESSAO LONGA (A218, 68 min, sem crash): 2125 programas, 1750 do cache, 375 traduzidos. fps media 27.4, mediana
  29.7, >=29 em 54%, <20 em 6%, GPU media 34.5 ms. 453 receitas novas: 273 pares sem receita (nem GOW3rehooked, que
  ja e usada, nem nossas; todos os shaders estao nos WADs), 155 spec diferente (a correcao dos descritores), 25
  alvos diferentes. 32 trechos <22 fps por 3+ s com a fila de compilacao vazia: GPU 38-59 ms (cenas limitadas pela
  GPU: efeitos/bau/vista de Hades).
- A219 (`adfed301`): 360p no menu. out/release_testers/: pasta para testadores SEM nada derivado do jogo (ini
  padrao, LEIA-ME, game/CUSA01623 vazio). FALTAM o NRO (tem o codigo do jogo recompilado) e o boot-linked.bin
  (a imagem do eboot): decisao do usuario.
- A220 (`421c02c9`): combos de debug (L+R+ZL+ZR captura, L3+R3 A/B da GPU) so com sdmc:/switch/gow3/debug_combos.
- A220b (`b0174b28`, BUILD DOS TESTADORES): bloco da pre-compilacao so conta como feito se o tcache_aot.idx da parte
  tem a versao atual do tradutor (antes, depois de uma atualizacao, os blocos velhos ficavam fora da juncao pela
  versao e nunca eram refeitos). out/release_testers/ (decisao do usuario: distribuir por Wormhole): switch/gow3/
  gow3_switch.nro (A220b) + boot-linked.bin + gow3_nx.ini padrao + game/CUSA01623 vazio; LEIA-ME.txt (PT) e
  MANUAL_EN.txt (dump exata: CUSA01623 01.02, eboot sha256 6e72330e9092e516...195b3c, param.sfo APP_VER 01.02;
  layout sdmc:/switch/gow3/game/CUSA01623/; receita do GOW3rehooked; forwarder Sphaira 39 bits + 4 nucleos;
  [Y] primeiro; controles; menu traduzido; relatar bugs). Maior arquivo da dump: BONUSGOW3DOC.BSF 4 185 015 442 B
  (< 4 GiB, FAT32 cabe; recomendado exFAT).
- CUTSCENES (relato: imagem nao aparece e o FPS cai): sao videos H.264 (BSF) decodificados pelo FFmpeg no
  runtime_videodec.c (HLE de libSceVideodec). Log A212b: "trava HLE, segurada por: libSceVideodec = 92 ms/s (8/s)",
  ~11.5 ms por quadro com a trava global segura (o resto do jogo parado), e so ~8 quadros/s; 1 thread do FFmpeg,
  yuv420p -> swscale -> copia linha a linha. A textura do video (1920x1080, sem mips) cabe no limite (so >2048 e
  recusada). Os logs das sessoes A218 so tem cutscenes puladas (skip_cutscenes estava 1 no inicio).
- A221 (`4c50bbbd`, NAO testada): libSceVideodec sem a trava HLE (hle.c, como libSceAjm); decodificacao numa fila
  propria no nucleo 3 (pcrt_video_offload, prio 0x3A; a thread do jogo espera trocada); FFmpeg com
  AV_CODEC_FLAG2_FAST e skip_loop_filter = AVDISCARD_NONREF; yuv420p escrito direto no NV12 do jogo (sem swscale e
  sem a 2a copia). Log "[VIDEO] 10 s: N chamadas, X ms em media (nucleo 3)".
- A221 no console (cutscene de abertura, skip desligado): FPS e som bons; "[VIDEO] 10 s: ~300 chamadas, 26-46 ms em
  media (nucleo 3)" = ~30 quadros/s de video decodificados (o nucleo 3 no limite as vezes). IMAGEM NAO APARECE. As
  texturas do video carregam e recarregam (luma 1920x1080 formato 1, croma 960x540 formato 3, buffers girando a cada
  6 MB; "1894 recarregadas"); por 300 frames os programas 1,3-10,4 (1/frame), 60 (~0.6/frame), 62 (~100/frame),
  61, 12.
- A222 (`6b9421dc`, instalada): sdmc:/switch/gow3/dk_video_diag (posto) -> a primeira luma de video (1920x1080
  formato 1) agenda uma captura 90 frames depois (trace de todos os draws + dump dos alvos em rtdump/).
- CAPTURA DO VIDEO (A222, frame 572, 288 draws): a luma decodificada esta CERTA (f571_tex_57200000: "THE MEASURE OF
  A MAN IS WHAT HE DOES WITH POWER - PLATO"; 95% = 16, preto de video). Draw #1 prog 60 (TRISTRIP 4 vertices) le
  croma 0x573fe000 + luma 0x57200000 e escreve o alvo 0x7e679f0000 (RGBA8 "1920x1080", 960x544 escalado) com blend
  src_alpha/1-src_alpha, z 1 w 0 LEQUAL no db 0x7e12530000, CULL 01 com frente CW e viewport Y POSITIVO (540/540);
  o draw #11 prog 61 compoe esse alvo no framebuffer. O alvo do video saiu PRETO (media RGB ~1, alfa 0). Suspeitos:
  culling (no deko3d a frente desse draw vira CCW: flipped=true para yscale>0) ou o teste de profundidade. Os outros
  draws de Y positivo (#6-#10) tem cull 00. Historico: log 102 achou "c4" (frente CCW) com faces perdidas; a correcao
  ia ser sem culling para CCW, revertida no log 103 (a causa la era a profundidade).
- A223 (`5d0b0b15`, instalada): [B] pula a cutscene (hle_pad_take_skip: B pressionado desde o ultimo flip; so com
  um .BSF de /CINEMATICS/ aberto e tocando: grava 0x1a79258 = 1 como o skip_cutscenes). Teste: dk_nocull_flip = 1
  (sem culling nos draws de Y positivo) + dk_video_diag.
- A223 com dk_nocull_flip: o video continua preto => NAO e culling. O alvo do video (A222) tem os 960x540 pixels
  TODOS = (1,0,1,0): a conversao YUV->RGB de um texel preto (Y16,U128,V128) => o draw cobre tudo, mas o UV e
  constante. Programa do video = livro #60, VS b581babc4ebfccc9 / PS cce323565f3e437c, embutidos no EBOOT (0x403700 /
  0x403800; 23 shaders OrbShdr no eboot, sem o cabecalho Gnmx: a ferramenta do PC nao traduz). Decodificado a mao:
  VS: v1 = v0>>1, v0 = v0&1, cvt f32, pos = (2*v1-1, 2*v0-1, 0, 1) (omod x2 + add -1), param0 = (v1, v0, 0, 1);
  PS: v_interp_p1/p2 attr0.xy -> image_sample luma/croma -> YUV->RGB. Suspeita: a entrada 0 do PS ligada a saida
  errada do VS ou sem interpolacao. Proximo: dump_glsl (posto) com tcache_r2 vazio (copia em
  out/backup_console/a223/tcache_r2_backup.bin) para ler o GLSL do programa no console.
- GLSL do programa 60 (dump_glsl, tcache_r2 zerado): VS e PS corretos (VS: posicao e out_attr0 = (vid>>1, vid&1);
  PS: texture(luma/croma, gow3_uv(attr0.xy)) -> YUV->RGB com alfa 1). Escala gow3_tex_scale4.zw = 1 para textura
  comum. CONCLUSAO: a copia da textura na GPU fica no primeiro quadro (preto: o video abre num fade). A deteccao de
  reescrita (TextureSum por amostras + densa periodica + intervalo maior para texturas "estaveis") nao ve texto
  branco sobre preto; "[cache igual]" da captura compara a mesma soma amostrada.
- A224 (`c9de4159`, instalada): gow3_dk_mark_written(endereco, tamanho) (qualquer thread; aplicado no BeginFrame:
  GuestTex sobre a faixa ficam pending = recarregam no proximo uso); runtime_videodec.c chama ao escrever cada
  quadro (PCRT_VIDEO_WRITTEN, pcrt_compat.h). Log "[VIDEO] textura ... marcada para recarregar". dump_glsl desligado.
- A224 no console: marcacoes funcionaram (4 "[VIDEO] textura ... marcada"), 914 recargas; o video CONTINUA preto =>
  nao era (so) a textura velha. Os dois draws de video por frame (#1 luma 0x57200000, #145 luma 0x57800000) tem as
  lumas com o texto (max 251). Resta: o UV interpolado chega constante, ou a copia na GPU errada.
- A225 (`dc08f529`, instalada; tcache_r2 zerado de novo, copia em out/backup_console/a224/): dk_video_test = 1 -> o
  PS do video (achado pelo fator 1.1644 + "vec2(fs_in_attr0.x, fs_in_attr0.y)") amostra por gl_FragCoord/960x540
  em vez do UV interpolado; = 2 -> mostra o UV como cor. DEPOIS DO TESTE: zerar o tcache_r2 de novo (o registro
  aponta para o modulo alterado).
- A225 (dk_video_test 1, programa 60 alterado para amostrar por gl_FragCoord): CONTINUA PRETO => nao e o UV.
- A226 (`1e4affcc`, instalada; tcache_r2 zerado): dk_video_test 3 = o PS do video escreve vermelho puro. Vermelho na
  tela => o caminho ate a tela funciona e o defeito e a textura na GPU; preto => o video nem chega a tela (problema
  depois do draw: composicao #11 prog 61 ou o flip).
- A226 (vermelho): OPENINGCREDITS (boot, antes do menu) PRETA mesmo com o PS vermelho; OPENINGINT (jogo novo)
  VERMELHA => dois problemas. [B] pulou as duas ("cutscene pulada pelo botao B"). Desde a A223 o usuario so via a
  OPENINGCREDITS (logs a223..a225 so tem ela), entao a correcao de recarga (A224) ainda nao foi vista na OPENINGINT.
  OPENINGCREDITS: o video e composto pelo draw #11 prog 61 = malha 3D (TRILIST 6 vertices, posicoes ~ (384,-9,-163)),
  z LEQUAL com escrita, cull 01, viewport normal (y -540); antes, #4 copia a profundidade do alvo 7 (0x7e093d0000,
  D32F 960x576, reconhecido como alvo) com z ALWAYS. Teste seguinte: dk_video_test 0 + tcache_r2 zerado (OPENINGINT
  com o shader real) e dk_no_cull = 1 (o plano dos creditos com culling nunca foi testado sem).
- dk_no_cull + shader real: OPENINGCREDITS e OPENINGINT ainda pretas (programa 60 recompilado normal, texturas
  marcadas). Revisao: A223-A225 so testaram a OPENINGCREDITS (composicao quebrada a parte), entao nada disseram do
  estagio do video; o "[cache f571 igual]" da captura compara somas amostradas (podem bater preto x texto).
- A227 (`80ca7fd3`, instalada; dk_no_cull 0, dk_video_diag 1): a captura grava tambem a copia da GPU de cada textura
  rastreada (QueueGpuImageDump: dkCmdBufCopyImageToBuffer -> f<frame>_texgpu_<end>_<w>x<h>_fmt<DkImageFormat>_load<f>.bin
  junto dos alvos). Decide se a GPU tem o quadro do video (texto) ou preto.
- A227 (captura na OPENINGCREDITS): a COPIA DA GPU da luma (f567_texgpu_2e2fe00000) = memoria do jogo byte a byte
  (min 0, max 247, mesma distribuicao, com o texto) => carregamento certo; o defeito e na amostragem. g_draw_fast vem
  desligado (escala zw = 1 em todo draw). Teste seguinte: dk_video_test 1 (UV por gl_FragCoord) na OPENINGINT (jogo
  novo), tcache_r2 zerado, captura desligada.
- dk_video_test 1 na OPENINGINT: preto. A227 mesmo frame: GPU luma com texto x alvo do video (0x2196bf0000) inteiro
  (1,0,1,0) => amostragem quebrada. Sampler: wrap/filtro do S#, LOD 0..16, sem vies, sem comparacao (parece certo).
  Descritores: livres so reusados 2 frames depois.
- A228 (`9ae4a413`, instalada; dk_video_test 5, dk_video_diag 1, tcache_r2 zerado): o PS do video grava R =
  texelFetch(luma, fragcoord*2) (imagem sem sampler), G = texture(luma, fragcoord/960x540) (com sampler), B =
  fract(attr0.x) (UV interpolado); a captura le o alvo do video.
- A228 (captura da OPENINGCREDITS): o alvo do video saiu TODO ZERO nos 3 canais (texelFetch, texture, uv.x) =>
  o draw do video nem escreve na OPENINGCREDITS (por isso nem o vermelho apareceu la); o (1,0,1) das capturas
  anteriores era o que ja estava no alvo. TODAS as capturas foram na OPENINGCREDITS (dispara no 1o video); a
  OPENINGINT (onde o draw escreve: vermelho visivel) nunca foi capturada.
- A229 (`8365b13c`, instalada): g_gow3_videos_opened (hle_file.c, cada .BSF de /CINEMATICS/) e dk_video_diag com o
  numero do video a capturar (posto "2" = OPENINGINT); dk_video_test 5 continua; tcache_r2 zerado.
- A229 no console (captura no 2o video): a OPENINGINT ficou AZUL com o dk_video_test 5 => o UV interpolado chega
  certo (canal B), mas texelFetch e texture() da luma devolvem ZERO: a imagem ligada ao ps_tex1 nao e a luma
  (vazia). A captura ficou no SD (rtdump) para a analise depois da beta. A OPENINGCREDITS: o draw do video nem
  escreve no alvo (problema a parte).
- BETA (28/11): out/GOW3NX_beta_A229.zip (51 MB) = out/release_testers/: NRO A229 (`8365b13c`, flags de debug
  desligadas por padrao), boot-linked.bin, gow3_nx.ini padrao, CACHE PRONTO gerado no PC (preload x86, 5 min, 12
  processos: 54770 programas, 13785 modulos, versao 042f022f6380d729; cobre todas as chaves do cache do console +
  150), recipes-hash2-aes.bin (GOW3rehooked, GPL-2.0-or-later, LICENSE_GOW3rehooked.txt), receitas proprias
  (receitas_proprias, antigas, livro_proprio, ingredientes), MANUAL_EN.txt (cache incluso, [Y] opcional, cutscenes
  pretas = B ou "Pular cutscenes") e LEIA-ME.txt. Ferramenta x86: host_stubs.cpp ganhou ui_settings_panel_*,
  g_settings e g_gow3_videos_opened. Console do usuario: dk_video_test/dk_video_diag = 0, tcache_r2 zerado.
- Beta instalada no console do usuario (A229 + cache gerado no PC, via DBI MTP: os 4 arquivos conferidos por md5; a
  1a leitura do dksh_pack.bin voltou vazia, a 2a bateu): jogo funcionando. Manual do pacote agora README.txt (texto
  simples, sem Markdown); post curto para o Discord a parte.
- A229 no console: a captura do 2o video NAO aconteceu (o gatilho ficava na CRIACAO de uma luma 1920x1080, e a
  OPENINGINT reusa as texturas/buffers da abertura). O resultado visual (azul com dk_video_test 5) ja diz: UV certo
  (B), texelFetch e texture() da luma = 0 => o draw liga OUTRA imagem que nao a da A227. Achado ao ler o codigo:
  textura NOVA com o limite do frame esgotado (MaxTextureLoadsPerFrame = 32, que as recargas do video tambem
  consomem) ou anel de upload passado da metade -> GuestTextureDescriptor devolve 0 -> placeholder, sem aviso.
- A230 (`98653b38`, NAO instalada): gatilho do dk_video_diag = 150 frames depois de o video N abrir
  (g_gow3_videos_opened); no trace, por textura do cache: "[gt d<descritor> l<frame da carga> pendente/recarregada]"
  e "[gt NAO CARREGADA: limite de cargas do frame | anel de upload]"; leitura de volta da imagem EXATA de cada textura
  grande do draw (f<frame>_texdraw_<end>_d<descritor>_<w>x<h>_fmt<f>.bin).
- A230 no console: a captura saiu no frame 4292, 150 frames depois de a OPENINGINT abrir, mas o jogo ainda carregava a
  fase (o draw do video, programa 60, so comeca ~frame 4500). No inicio da OPENINGINT a decodificacao levou 1 a 5.6 s
  por quadro (nucleo 3 disputado com o carregamento) e depois 20-57 ms (~17 quadros/s).
- A231 (`2888c3be`, instalada): gatilho = 90 quadros decodificados (g_gow3_video_pictures, hle_thread.c) depois de o
  video N abrir.
- A231 CAPTUROU a OPENINGINT (frame 2772, draw #1 e #12 do programa 60, blend desligado, z LEQUAL com escrita): as
  lumas EXATAS do draw (texdraw d154 e d156, lidas de volta da imagem da textura) tem o logo no centro (x 910-998,
  y 500-611; ~5600 pixels > 40), mas o PS (dk_video_test 5) leu 16 em TODOS os pixels (texelFetch e texture), com o UV
  variando. => a unidade de textura ve uma imagem toda preta (o 1o quadro), o motor de copia ve o quadro atual.
  Sem compressao de hardware; o pool nao realoca; descritores so liberados em despejo (0 despejos).
- A232 (`a54ed0ce`, instalada; dk_video_test 0, dk_video_diag 2, dk_tex_recreate 1, tcache_r2 zerado): no trace,
  "desc ok / DESC DIFERENTE" (a entrada da tabela x um descritor feito agora da imagem da textura);
  dk_tex_recreate: textura grande reescrita => ReleaseTexture + nova imagem e novo descritor (goto make_new).
- A232 (dk_tex_recreate): texturas do video recriadas a cada recarga (log "recriada (descritor N liberado)"), mas o
  alvo do video continua (1,0,1) uniforme com a luma (memoria) tendo o logo. Sugestao do usuario (testar o video fora)
  descartada: o decodificador ja e comprovado (quadros certos na memoria; a versao de PC usa o mesmo e mostra as
  cutscenes); o defeito e entre a textura e o shader na GPU do Switch.
- Hipotese: cache de descritores da GPU (so invalidado no inicio do frame; texturas criadas/recarregadas no meio do
  frame; indices reusados). A233 (`e3865cf2`, instalada; dk_tex_descfix 1, dk_tex_recreate 0, dk_video_diag 2):
  depois de criar ou recarregar uma textura, regrava o descritor e dkCmdBufBarrier(Full, Image|Descriptors|L2Cache).
- A233 no console: continua preto. Trace: "recarregada desc ok" (entrada da tabela = descritor da imagem), luma do draw
  (texdraw, copia da GPU) com o logo, alvo (1,0,1,0) uniforme. Notas: o alvo sai com ALFA 0 apesar de o PS gravar
  w = 1.0 (formato de exportacao?); placeholder e branco (nao explica o 16); sem pressao de heap; 2 draws de video
  por frame (#1 buffer A, #12 buffer B, ambos com o logo na copia da GPU).
- Leitura do codigo: imagens do jogo sobem pelo motor de copia (dkCmdBufCopyBufferToImage + barreira Full/Image); a
  copia de volta (tambem pelo motor de copia) ve o quadro novo, a unidade de textura ve um quadro preto.
- A234 (`479b4ad2`, instalada; dk_video_linear 1, dk_tex_descfix 0, dk_video_diag 2): texturas R8/RG8 2D de 1 nivel
  >= 1 MB (as do video) viram imagens PITCH-LINEAR num bloco proprio CpuUncached|GpuUncached, escritas pela CPU
  (WriteCpuLinear: memcpy das linhas + barreira Image|L2) na criacao e em cada recarga: sem motor de copia.
- A234 no console: continua preto. As texturas viraram lineares escritas pela CPU (log), a luma do draw tem o logo e o
  alvo do video segue (1,0,1,0) uniforme => NAO e o motor de copia. (1,0,1) = YUV (16,128,128): o PS le luma 16 e
  croma 128 em todo pixel = texel (0,0) ou a MEDIA da imagem (media da luma 16.29). Usuario: legendas e audio
  aparecem, acha que e a camada; mas o vermelho (A226) e o azul (A231) chegaram a tela => a camada funciona.
- A235 (`640af708`, instalada; dk_video_test 6, dk_video_linear 0, dk_video_diag 2, tcache_r2 zerado): PS do video em
  4 quadrantes: TL luma em (968,590) [236 no quadro capturado] + textureSize/2048; TR gl_FragCoord/256 + luma ali;
  BL gow3_tex_scale4[1] (z, w, x/2); BR texture() no texel do logo + croma. Trace: "[ubo1 ps ...]" (escalas do PS).
- A235 no console: os blocos nao apareceram porque o parser do dk_video_test so aceitava 1-5 (sonda 6 ignorada; no
  log nao ha "programa 60 alterado"). O trace novo mostrou: Gow3Draw do PS = 1,1,1,1 nas unidades 0 e 1 (escalas ok).
- A235b (`5da3a79b`, instalada; parser 1-9; tcache_r2 zerado): mesma sonda de 4 quadrantes.
- A235b (sonda 6, OPENINGINT f2356): TL = luma em (968,590) lida 16 (a copia da GPU e a memoria tem 236 ali),
  textureSize = 1920x1076~1080 (certo); TR gl_FragCoord certo, luma por fragcoord 16 em tudo; BL escalas 1,1,0.5
  (certas); BR texture() no logo 16, croma 128. => a unidade de textura le uma imagem 1920x1080 PRETA com o descritor
  que a CPU escreveu certo => hipotese: a GPU ve uma copia ANTIGA do descritor (tabela CpuUncached|GpuCached: a CPU
  escreve na DRAM, uma linha guardada no L2 da GPU fica com o descritor do dono anterior do indice, ex. uma luma
  antiga preta).
- A236 (`8489bc42`, instalada; dk_desc_uncached 1, dk_video_test 0, dk_video_diag 2, tcache_r2 zerado): tabelas de
  descritores GpuUncached (flag); trace com "[tic cpu <hex>]", "[img gpu 0x..]" e rtdump/f<N>_ticgpu_d<i>.bin (o
  descritor copiado pela GPU no ponto do draw).
- A236 no console: continua preto. Descritor da luma como a GPU o le (copia) = o que a CPU gravou (R8 1920x1080,
  bloco 16 GOBs, endereco 0x53d314000 = mapeamento de imagem, +16 MB do endereco "pitch" do bloco). => nao e
  descritor antigo. Junto com a A234 (imagem linear escrita pela CPU tambem lida preta): a unidade de textura nao le
  essa imagem => suspeito: o HANDLE de textura que o PS usa (constbuf do driver) nao e o i160 ligado.
- A237 (`ffd491e8`, instalada; dk_desc_uncached 0): trace "[handles ps ...]" (os ligados) e
  rtdump/f<N>_handles_ps_draw<k>.bin = os 32 handles do PS no constbuf do driver copiados pela GPU antes do draw 60.
- A237 no console: handles do PS no constbuf do driver (copia da GPU antes do draw 60) = os ligados (draw #1
  01a000a1/01a000a2, #12 01a00076/01a00077: imagem 0xa1/0xa2 e 0x76/0x77, sampler 0x1a). Cadeia inteira confere:
  handle -> descritor (copia da GPU = CPU) -> imagem (copia da GPU com o logo), e o PS le preto.
- Historico: a cutscene APARECEU no deko3d no log 94-95 (nao so no GL); quebrou depois.
- A238 (`76821abb`, instalada; dk_video_pattern 1): a luma 1920x1080 R8 do video vira padrao conhecido: listras
  verticais (200/60, 64 px) na CRIACAO e xadrez (220/30, 64 px) em cada RECARGA. Tela: listras = o sampler so ve a
  carga da criacao; xadrez = ve as recargas; preto = nenhuma.
- A238 no console: OPENINGCREDITS = LISTRAS (o sampler ve so a carga da criacao, embora o log tenha centenas de
  recargas nessa hora); OPENINGINT = XADREZ (ve recargas). O draw da OPENINGCREDITS escreve sim (A228 enganou).
- A239 (`ea8cba32`, instalada; dk_video_pattern 1): o xadrez de cada recarga tem brilho 40+4*(n%50) (n = numero da
  recarga); trace "[padrao X, recarga N]" => o alvo diz QUAL recarga o sampler ve.
- A239 no console (usuario: "nenhuma diferenca" = xadrez parado): na captura a GPU ENVIOU 196 (d160) e 200 (d162,
  recarga 541) e a copia de volta das duas imagens tem 196/200; o DESENHO mostrou ~137 (= recarga 524). Descritores
  nunca reaproveitados (212 em uso, nenhum despejo).
- Codigo-fonte do deko3d (github devkitPro/deko3d): bloco com DkMemBlockFlags_Image e mapeado 2x (pitch e
  generic_16Bx2); imagem usa o generic (por isso o descritor = endereco "pitch" + 16 MB). dkCmdBufCopyBufferToImage
  usa o MESMO m_iova da imagem que o descritor => motor de copia e unidade de textura leem o mesmo endereco virtual
  e veem conteudos diferentes (a textura presa numa versao antiga). Barreira Full = SetReference + NoPrefetch;
  L2Cache = MemOp L2FlushDirty + L2SysmemInvalidate.
- MakeBlock usa storage nosso (aligned_alloc + memset + flush, desde o log 157); a A234 (CPU escrevendo a imagem
  linear) nao era valida: o storage e memoria com cache da CPU e nao havia flush.
- A240 (`88fa13bb`, instalada; dk_video_fresh 1, dk_video_pattern 0): cada recarga de textura grande vai para um
  BLOCO NOVO proprio (novo descritor), o antigo destruido 8 frames depois.
- A240 no console: preto mesmo com bloco novo por recarga. Usuario autorizou controle autonomo do console
  (sys-botbase: tools/autotest.py fecha o jogo, instala NRO + flags, abre pelo HOME, tira capturas de tela, traz o log).
  O Eden NAO roda deko3d (doc linha 952), entao os testes sao no console.
- r01 (A241, padrao com anel de envios): a OPENINGCREDITS usa 24 lumas em rodizio; o desenho mostrava as listras da
  CRIACAO da 1a luma (valor 40 = seq 0) para qualquer descritor ligado. r03/r04 (A243/A244): trocar pelo branco o
  descritor da 1a luma ou o da luma LIGADA nao mudou nada => a tela nao vinha do desenho atual. r05: dk_no_occl nada.
- r06 (A245, dk_video_clear: alvo do video pintado de magenta antes do draw): TELA MAGENTA => O DRAW DO VIDEO NAO
  ESCREVE NADA; o preto/listras eram sobras dos primeiros quadros. Toda a investigacao de textura (A222-A244) foi rastro
  falso. r07 dk_no_cull: magenta. r08 offsets: v0 i0 (nao e). r09 (A247, sem teste de profundidade so no programa 60):
  O VIDEO APARECEU ("THE MEASURE OF A MAN...", "A SANTA MONICA STUDIO PRODUCTION").
- Causa: o PS do video desenha um quad de tela cheia em z 0 (janela 0.5) com LEQUAL + escrita de profundidade num
  buffer que o PS4 limpou (provavelmente limpeza rapida por HTILE) e nos nao: o teste falha em todo pixel.
- A248 (`4484c13c`, instalada; TODAS as flags de teste em 0): IsVideoPixelShader (fatores BT.709 1.1644/2.1124/
  1.7927/-0.2133/-0.5329 como literais no codigo GCN do PS, >= 4 deles) marca o programa (p.video, independe dos
  caches); o draw dele vai sem teste/escrita de profundidade. dk_video_keep_depth volta ao antigo. r10 (sem flags):
  abertura com video, menu, Novo Jogo/Deus: a OPENINGINT aparece inteira a 30 FPS. Log: "[VIDEO] programa 60 e o
  das cutscenes (YUV->RGB): desenhado sem teste de profundidade".
- Pendente: a limpeza de profundidade que falta (HTILE) pode afetar outras cenas; sdmc:/switch/gow3/rtdump/ tem
  centenas de MB de capturas (apagar via DBI). Codigo de diagnostico A230-A247 fica, atras de flags desligadas.
- TESTER (.logs_testers/logs_gow3 (user_mogul), beta A229): "tudo azul no menu" = o log mostra "OpenGL 4.3 Mesa":
  o deko3d so ligava com o arquivo sdmc:/switch/gow3/deko3d (gpu_gl.c), que existe no console do desenvolvedor e NAO
  estava no pacote => todo tester rodou o renderizador OpenGL antigo. Tambem so no SD do desenvolvedor: tex_max_dim
  512 (padrao 256), tex_budget_mb 384 (padrao 192), dk_tcache_fresh (tcache_r2.bin).
- A249 (`13c13e1e`, instalada; r11 ok: deko3d, texturas 512/384 MB, tcache_r2, video detectado, cache AOT valido):
  deko3d e o padrao (OpenGL so com sdmc:/switch/gow3/opengl), tex 512/384 MB padrao, tcache_r2 padrao
  (dk_tcache_old volta ao antigo). Pacotes: out/GOW3NX_beta_A249.zip (completo, 51 MB) e
  out/GOW3NX_update_A249.zip (so NRO + README, 17 MB). README: secao "WHAT IS NEW IN A249".
- Pacotes A249 refeitos com o arquivo vazio switch/gow3/deko3d (salvaguarda para quem ficar com o NRO A229).

## 2026-11-30 — cutscenes com atraso e audio fora de sincronia (A250)

- Usuario: as cutscenes aparecem, mas com atraso no video e audio fora de sincronia.
- Causa: H.264 em software (ffmpeg, 1 thread no nucleo 3): 25-90 ms por quadro 1080p (r11 A249: OPENINGINT a 17-18
  quadros/s contra os 30 do video). O player do jogo (FUN_001f1d20, estado 4) avanca o relogio 1/fps por frame, puxa
  para a posicao do audio XVAG (FUN_0026e3d0) quando a diferenca passa de 1 frame e descarta os quadros atrasados
  ate o alvo (relogio*30): sincroniza sozinho SE o decodificador passar de 30 quadros/s. As AUs nao tem pts (-1).
  A thread my_decode_thread (FUN_002e1a10) so decodifica e enfileira.
- A250 (`677e4d36`): o switch-ffmpeg 7.1 do devkitPro tem o hwaccel nvtegra (averne): H.264 no NVDEC.
  src/runtime_videodec.c: um AVHWDeviceContext NVTEGRA para o processo todo, get_format escolhe AV_PIX_FMT_NVTEGRA
  (senao software), av_hwframe_transfer_data para NV12. sdmc:/switch/gow3/video_sw: software como antes.
  r12/r13: 30 quadros/s, ~14-20 ms por chamada (conversao block linear -> NV12 pela CPU ~12 ms).
- A250c (`230d8ef6`): destino da conversao com pitch e endereco alinhados a 256 => o VIC converte (hardware).
  Por chamada 4-6 ms (conversao ~2 ms, copia ~1.7 ms). video_cpu_copy: conversao pela CPU (A/B). r15: imagem certa,
  legendas casando com a imagem (no r13 a legenda do Olimpo saia sobre tela preta).
- A250d (`f856fe82`, instalada): estatistica a cada 5 s de video no log ("[VIDEO] 5 s: N chamadas, N quadros; por
  chamada X ms (envio, recebimento); por quadro: conversao, copia").
- Resta: no inicio da OPENINGINT (a fase carregando ao lado) os primeiros ~6 s de quadros saem a ~160 ms por chamada
  (envio 122 ms: o nvservices/nucleo 3 ocupados com a carga); o trecho e escuro/narrado e o player resincroniza com o
  audio depois. Ideia se incomodar: manter o AVCodecContext/pool do NVDEC entre videos.
- Usuario (A250d): "ficou otimo, nao senti a queda". Pacotes A250: out/GOW3NX_update_A250.zip (NRO + deko3d + README)
  e out/GOW3NX_beta_A250.zip; README "WHAT IS NEW IN A250".

## 2026-11-30 — resolucao no overlay (A251) e medidas para otimizacao

- A251b (`6d080e10`, instalada): o overlay mostra as linhas renderizadas ("FPS 30.0 33ms 540p", g_scale*1080;
  " DIN" com a resolucao dinamica ligada); glifos p/D/I/N; faixa escura do tamanho do texto (198 px max).
- Luta inicial (r18, 540p, sem atacar): quadro ~43 ms (22-24 fps), GPU ocupada 33-39 ms (1250-1500 draws,
  ~25 us/draw), host 0 (main) 94%, thread de GPU grava ~22 ms e espera o jogo ~19 ms => CPU do jogo e GPU quase
  empatadas no limite.
- A/B na luta (bench_luta 150 s, abcmd 6): "clock gpu 768 | clock gpu 921" = 26.15 / 28.20 fps. INVALIDO: o usuario
  avisou que o sys-clk dele trava a GPU em 768 por seguranca, e as leituras do clock efetivo (clkrstGetClockRate,
  "[CLOCK] t=90/150/210s") nos trechos de 921 mostram 768. O sys:clk aceita o override acima do limite e mantem o
  limite. => a diferenca de +7.8% e o RUIDO de um A/B de luta (~8%, mesmo alternando a cada 6 s).
- A251c (`ccd7bdf3`, instalada): clocks_nx.c guarda a taxa que o sistema informa a cada tick do watchdog (3 s);
  nx_clock_get_mhz devolve a efetiva (o menu mostra "921 MHz (em uso: 768)"); com 2 ticks seguidos diferentes do
  pedido, loga uma vez "[CLOCK] GPU pedido em 921 MHz, mas o sistema segue em 768 MHz (limite do gerenciador de
  clock)". r20: confirmado no console.

## 2026-11-30 — HTILE (A252) e analise da luta para chegar perto de 33 ms

- HTILE: o jogo nunca limpa HTILE por fill/DMA/compute ("marcados por fill 0, por dispatch 0"); as limpezas sao por draw
  (depth_clear_enable, ~4 por quadro). No PS4 um HTILE zerado (ZMask 0) = tile limpo (le DB_DEPTH_CLEAR).
- A252 (`db65325d`, NAO usar): mexeu no gow3_render_common.* => hash do tradutor mudou => cache AOT ignorado e
  tcache_r2 do console recomecado (tinha 14 programas). REGRA: gow3_render_common.* entra no translator_hash.cmake.
- A252b (`882807da`, instalada): ApplyClears, na 1a vez que um HTILE aparece sem limpeza pelo proprio draw, amostra 64
  palavras; ZMask 0 em todas => limpa a profundidade com DB_DEPTH_CLEAR (g_htile_seen no dk.cpp; dk_htile_old desliga).
  Log "[deko3d] HTILE ... visto pela 1a vez". r24 na luta: 3 HTILEs limpos pelo proprio draw; o 4o (profundidade 1024x640,
  LEQUAL, aparece com o R_SoulCerberus00.WAD) NUNCA era limpo => comecava em 0.0 e todo draw LEQUAL nele falhava; agora
  limpo como no PS4. Hash do tradutor 0x18da39f9f9fa9080 (cache AOT valido).
- Video (trace r23, A251c com dk_video_keep_depth): o draw do video e o 1o do quadro, LEQUAL sem escrita em z 0.5, sobre
  a profundidade 0x2fceb30000 que o quadro anterior escreveu (prog 4 ALWAYS num alvo 960x544, prog 61 LEQUAL). Nao e HTILE:
  e profundidade compartilhada entre alvos de tamanhos diferentes. O desvio da A248 continua necessario.
- Luta (540p, A252b): GPU por programa (quadro medido): prog 50 (filtro de 25 amostras, PS 226 registradores) 3.3 ms em
  1 draw; prog 51 (226 regs) 0.84; prog 85 (composicao final, 62 regs) 1.9; prog 82 1.2; prog 95 0.95; compute 2 0.84.
  Passadas: principal 12.7-14.9 ms (~560-680 draws), pre-passada de profundidade 960x576 (1920x1152 a 0.5) 4.6-6 ms com
  ~555 draws (NAO e sombra: sombras e motion blur ja vem desligados por padrao desde o log 154, gfx_com_sombras /
  gfx_com_motion_blur, scripts/game_patches.py); as "0 draws fmt 28" de ~0.9 ms sao os 3 buffers de flip (composicao final + HUD, um por quadro).
- PS do prog 50 (envydis): 25 tex seguidos cada um de degamma manual (pow por lg2/ex2: 75 por pixel) => 226 regs; com o
  agendamento seguro nivel 2 cada tex espera tudo. Nivel 0 (dk_unsafe_sched, r26): prog 50 igual (3.23 ms) => o custo e o
  degamma manual + ocupacao, nao o agendamento. O degamma vem do S# force_degamma (resource_patching_pass.cpp:
  ApplyForceDegamma); prog 85 tem 21 pows, prog 144 3. Hardware: view sRGB (TIC) no lugar do pow => ~-4 ms de GPU, mas muda
  o tradutor (cache AOT a regerar e redistribuir).
- Linha do tempo da luta: a GPU termina o quadro anterior ~13 ms depois do envio e espera; o envio do jogo leva ~40 ms. main
  = 21.6% das amostras (~65% de um nucleo, ~27 ms/quadro); h0 94% (workers ocupam o resto), h1 16% (workers fora dele desde
  A189; a thread de GPU 52-58% do n1), h2 80% (brbDriver + workers). Espera pela trava HLE na luta ~95 ms/s: sema_signal
  29.8 (4659/s), sema_wait 20.5, usleep 17.3 (6986/s); seguram: escalonador 59, sceAudioOutOutput 22.6 ms/s (188/s =
  0.12 ms por chamada com a trava), usleep 16.

- Revisao dos repositorios (30/11; desde 25/11): GOW3rehooked +101 (mesmo EBOOT): chaves Bloom (patch no fxBloom, cmp byte
  [rbx+0x469],0), Motion Blur e Depth of Field (pelo hash OrbShdr do PS: blur 0x107d87f9d56574cf, composicao do blur
  0xabd418f2b4587d5d, composicao do DoF 0x1b4f84d1cc5f5f9e; DoF: zera as palavras 0,1,4-7 do CB0 de 80 bytes quando f[4..6]<0,
  f[7]>0, f[8]~1); correcoes de PC em alta taxa de quadros. mkdd-nx +4 (docs/OPTIMIZATION.md: "nunca segurar trava
  compartilhada em I/O lento", perfilar janelas lentas, tudo com chave). renut_nx_ultimate_base +16 (ports 284-462;
  docs/media-compression.md: H.265/Opus/LZ4-ZXC para diminuir os arquivos do jogo; port 251: estagio de comandos deko3d no
  nucleo 3). Demais sem novidade desde 25/11.
- fps_cap do ini do console de desenvolvimento 60 -> 30 (pedido do usuario; padrao do port e dos testadores ja era 30).
- A253 (`55ee6682`): semaforos (sceKernelWaitSema/SignalSema) sem a trava HLE no caminho comum (contador atomico +
  waiters, trava so para dormir/acordar, como os mutexes); scePthreadEqual sem trava. A253b (`9a68c56a`): live "semalock",
  "audiolock" para A/B. A253c (`7c4735ab`): sceAudioOutOutputs sem a trava (so o sleep de ritmo a pega; o sink tem mutex
  proprio e faz IPC do audout). A253 tinha soltado a trava so em volta do sink: falhas de audio 229-272 (o rt esperava para
  retomar a trava) => desfeito.
- A/B na luta (bench_luta 150 s, abcmd 6, ordem invertida na 2a rodada): audiolock 1|0 = 24.95/26.04 (206/5 falhas) e
  23.27/21.31 (0 primeiro: 62/201); FINAL contra o original (semalock 1;audiolock 1 | 0;0): 21.04/21.66 (200/143) e
  22.47/23.39 (0 primeiro: 187/132) => sem ganho mensuravel (ruido de ~4-8% por rodada); as esperas pela trava eram ~2-3% do
  tempo dos hosts. Mantido (correto, menos disputa). Nas janelas mais pesadas da luta a GPU fica em 40-43 ms = o quadro.
- A254 (`6aab8580`): log "[deko3d] programa N: PS orb <hash> VS orb <hash>" (rodape OrbShdr) com o nome dos efeitos do
  GOW3rehooked. r37: prog 85 = composicao do DoF (0x1b4f84d1cc5f5f9e, 1.9 ms); prog 50 (2bc9925fbe43d0aa, 3.3 ms, 226 regs)
  = desfoque de 25 amostras da cena reduzida 480x270 (0x..e30000 -> 0x..ed0000), lido pela composicao (ps_t4); prog 51
  (77d0d9c9be43d0aa, 0.84 ms) = o mesmo em 240x135. => o DoF custa ~6 ms de GPU por quadro na luta.
- A255 (`51b83c2b`, NAO usar): chave de DoF pulando os desfoques pelo hash => no MENU a imagem ficou quase toda branca com
  dof 0: os desfoques 50/51 nao sao so do DoF. A255b (`7df876a3`): pula um desfoque so se, no quadro anterior, o alvo dele foi
  lido apenas pela composicao neutralizada (g_readers_now/last por alvo amostrado; g_dof_neutral marcado no BindStageBuffers,
  que roda antes das texturas). Menu OK com dof 0. Na luta: composicao com o foco zerado 300/300 quadros (CB0 ubo 80 bytes:
  0 0 0.6 0 0 0 0 0 1 2 2.94 -1.94 depois de zerar), mas 0 desfoques pulados.
- A255d (`d3fe5873`, instalada): log de quem mais le os desfoques: alvo do prog 50 (480x270) lido pela composicao E pelo prog
  83 (PS orb 877f989d3a1f489e: le a cena reduzida + o desfoque, escreve outro 480x270); alvo do prog 51 (240x135) lido pelo
  prog 53 (d19858a2525ec988: sobe a piramide somando, 120x67 -> 240x135 -> 480x270, blend aditivo). => piramide de desfoque
  compartilhada (padrao de bloom) que a composicao do DoF tambem usa: desligar o DoF so muda a imagem, sem ganho de GPU.
  Proximo para ganhar GPU: o Bloom pelo flag do proprio jogo (GOW3rehooked: fxBloom, cmp byte [rbx+0x469],0 -> caminho
  inativo; exceto nos menus, cujo texto depende dele) cortaria a piramide inteira no jogo.
- Chave "Profundidade de campo" no menu (aba Video; gow3_nx.ini depth_of_field, padrao 1; live "dof 0|1"). live "congelar 1|0"
  (passo do motor quase zero) NAO congela o mundo (capturas de controle diferem igual): o passo so limita quadros longos.
- Usuario testou o DoF: quase nenhuma diferenca visual. Pediu a chave do Bloom.
- A256 (`33aefc4b`, instalada): Bloom pelo flag do jogo (GOW3rehooked/SpartanPort #957/#1177): assinatura "80 bb 69 04 00 00 00 48
  89 da 0f 84 .." em RVA 0x161efb (cmp byte [rbx+0x469],0), je em 0x161f05 -> 0x1626ea (caminho inativo); flags de menu
  inShell/inPauseMenu/inPowerUpMenu (dwords) em 0x4203d0/d4/d8 (assinatura das 3 LEAs em 0x1f109). game_012.c L_0x161f05:
  goto se F_zf || !(g_gfx_bloom || menus) (extern no bloco, sem mexer no x64ctx.h => so game_012.c recompila);
  scripts/game_patches.py documenta a forma pre-promocao. gow3_nx.ini bloom (padrao 1), menu Video "Bloom", live "bloom 0|1".
- A256 no console: menu igual com bloom 0 (excecao dos menus). Quadro medido na luta: com bloom 0 o prog 50 (3.3 ms) e a piramide
  somem (o jogo nao envia); composicao do DoF (1.9 ms) e prog 82 (1.2 ms) ficam. A/B de FPS na luta (2 ordens): 25.14/25.59 e
  23.42/23.56 => sem ganho de FPS: a luta e limitada pela CPU na maior parte das janelas; a GPU economizada (~4-5 ms) vira folga.
- Bloom: usuario viu pouca diferenca e decidiu manter LIGADO (padrao 1 ja e o da build).

## 2026-12-01 — logs do tester mogul (A249, 2 sessoes de ~2h30) e correcao do orcamento de texturas (A257)

- .logs_testers/logs_gow3_a249 (user_mogul_2) e logs_gow3_partida3 (user_mogul_3): sem crash nas duas (o crash.txt e o mesmo
  arquivo velho nas duas pastas). Tester com GPU em 614 MHz (hoc:clk; gow3_nx.ini gpu_mhz=614) e skip_cutscenes=1.
- Sessao 1: Bas* -> Pos600-900 (Poseidon) -> Hds* -> Hds500 (Hefesto) -> hds666 (antes da sala de Hades). O heap livre caiu de
  2050 MB a ~72 MB em t=5586 s (93 min); com 71 MB (logo abaixo dos 72) TextureMemoryPressure cortou 16 MB por checagem (1/s)
  de 384 ate 48 MB em ~30 s (despejar nao devolve heap na hora: blocos de 16 MB do pool) e so crescia de volta com > 320 MB
  livres; o heap voltou a 260-310 MB e o orcamento FICOU em 48 MB: 53906 texturas recusadas, 24744 despejadas => HUD em
  quadrados perto da sala de Hades. Antes de t~3257 nenhuma recusa/despejo: o bug de textura no Poseidon (t~667-986) e outro.
- Sessao 2: save em Hds600 -> hds666 (fila de shaders 22 ao carregar) -> luta com Hades (Hds675AI1Hades) -> Hds690.
  Luta com Hades na sessao 1: 13-19 fps, GPU 47-89 ms (a 614 MHz).
- Programas: 2500 do cache AOT e 118 traduzidos no console (sessao 1). Regressao do heap usado (2 sessoes): ~0.4 MB por
  programa + ~2 MB por MB de pool de texturas, mas sizeof(Shader::Info) 6816, Regs 212992 (so em CompileJob, liberado no
  Settled): correlacao com as fases novas. status.txt: 1654 MB sob demanda (806 faltas) no fim => o jogo toca paginas novas
  dos arenas a cada fase e nunca as devolve; divide o limite de ~3.2 GB com os nossos ~740 MB fixos de blocos de GPU
  (upload 2 x 80 MB, vertices 336 MB, codigo 48 MB, alvos, pool).
- A257b (`0573647d`, instalada): TextureMemoryPressure: corte para (o que as texturas ocupam - 64 MB), minimo 48, 5 s entre
  cortes; cresce 32 MB a cada 2 s com texturas recusadas e heap > 192 MB, ate o orcamento configurado. Linha "[deko3d] memoria:"
  com alvos, blocos de GPU (g_block_bytes, MakeBlock/DestroyBlock) e jogo no heap (gow3_guest_heap_bytes, x64ctx.c: so os
  blocos pequenos via malloc; 0 MB na luta). r46: no inicio blocos de GPU 739 MB, heap livre 1711; na luta 812 / 1072.
- Anel de upload nas sessoes do tester: maximo tipico <= 20 MB por quadro, pico 33 MB (capacidade 64 MB): da para enxugar.
- tools/luta.sh, tools/ab_luta.sh, tools/live_cmd.py (scripts de teste no console, antes no scratchpad que foi limpo).

## 2026-12-01 — sessao do usuario ate o Poseidon, capturas, rajadas de compilacao (A258)

- Sessao do usuario (A257b, ~19 min, out/capturas/2026-12-01_usuario: gow3.log, rtdump 430 MB via DBI MTP): sem crash (o
  crash.txt do SD e o historico acumulado). Depois do PSDNXDEATH o jogo carregou POS950, HADESBLUE, HDS025, KR_FALL_YELL e
  R_SOULRIVER e ficou ~110 s desenhando a mesma vista (298 draws, 30 fps) ate o usuario fechar ("vista de montanha"). Na
  sessao 1 do mogul, no mesmo trecho, um quadro de 62 s e depois seguiu: trecho lento/preso a investigar com o save.
- Capturas (L+R+ZL+ZR, debug_combos criado no SD): f10957 feixe (normal no usuario); f23113 ataque do Poseidon a Gaia: os 3
  buffers de flip mostram um objeto grande num quadro e uma forma verde esticada nos seguintes (malha dinamica errada); f25072
  correntes das laminas: elos dourados soltos. Suspeita: geometria reescrita pelo jogo a cada quadro x cache de vertices
  (soma por amostragem; faixa "estavel" conferida a cada ate 8 quadros, vstable). A testar com vstable 1 / vcache 0.
- Flags do SD do usuario: todos os de diagnostico em "0"; dk_trace_frame estava "4600" (sobra dos meus testes: um trace por
  sessao) -> "0".
- receitas_proprias.tsv mandado pelo mogul = o do pacote (mesmo md5 e3c3bbaf): pedir o do SD dele. O do console do usuario
  tem 857 KB (era 526 KB no pacote).
- A258 (`dc855486`): ajudantes de compilacao (BurstMain, nucleos 0 e 2, 0x2B, acima dos hosts 0x2C) quando >= 3 programas
  esperam: UAM primeiro se nenhum UAM roda (g_uam_lock: o Mesa 19 do UAM tem estado global, um de cada vez), senao traducao;
  TranslateOne/UamOne fatorados; log "[deko3d] rajada de compilacao: pico N, vazia em X s"; dk_burst N (0-2), live "burst N",
  "burstmin N". A258b (`3adebe68`): durante a rajada o UAM so nos ajudantes (no nucleo 3 o p90 era ~2 s).
- Teste de estresse (no_shader_cache=1: tudo traduz e compila, sem tocar arquivos), ate a luta: sem ajudantes (r47) a fila
  chegou a 155 e nao esvaziou em 210 s (traducao med 284 ms esperando 12 s, UAM med 895 p90 1881); A258 (r48) pico 56 vazia em
  106.7 s (traducao 346 sem espera, UAM med 453 p90 1997, fila UAM 2 s); A258b (r49) pico 76 vazia em 75.6 s (UAM med 335 p90
  1701), MAS o jogo congelou ~27 s sem quadro (ajudantes acima dos hosts). O UAM serializado (~0.3-1.7 s por programa) e o
  limite: 20 programas ~10-17 s. Para <= 5 s: UAM em paralelo (estado global do Mesa: gl_ctx estatico, tipos GLSL; log 134
  crash em glsl_type::std140_base_alignment com 2 compilacoes) ou UAM mais rapido.

## 2026-12-01 — EBOOT decompilado; colheita de checkpoints (A259)

- O EBOOT inteiro decompilado com o Ghidra 12.2 (6490 funcoes, 77 MB), um arquivo por funcao, para consulta por endereco.
- Achados no EBOOT (enderecos do ELF):
  - 0x1f750 = os comandos nativos da VM de scripts do jogo (switch de 0x115 casos, tabela em 0x22370; r14/rcx = pilha de
    argumentos, [r14+0x240] = topo). Caso 6 = LoadWad(nome) ("======== LoadWad ('%s') ========"): compara com o WAD atual
    (0x10fa0, nome sem "WAD_") e chama 0x1033e0(2, {novo, atual}) = conjunto de WADs residentes do streaming. Caso 0x4b =
    CheckPoint(): marca 0x40d288 = 1 (gravado depois), indice da fase em 0x3c27d0.
  - Save = fluxo serializado (0xc3a80 grava, 0xc3b80 le; buffer 0x44000 em DAT_0044df58, magic 0xc0ed0004). Cabecalho: nome
    da camera do checkpoint em 0x58 ("RCM_..."), WAD em 0x90 ("WAD_Pos350"), posicao do Kratos em 0x108 e matriz em
    0x16c..0x1a8; depois blocos por fase. Montar um save do zero nao e viavel (desserializacao de ~1200 linhas, varios
    subsistemas); trocar a fase exige uma posicao valida dentro dela.
  - As strings /app0/EXEC/debug/F*KeyBindings.txt e ICEDebug sao so entradas da tabela de arquivos do disco: nao ha menu de
    desenvolvedor.
- Cobertura (out/shader_scan x receitas do usuario + mogul): os WADs tem 27206 PS e 738 VS unicos, mas o jogo desenha uma
  fracao: no Poseidon (jogado inteiro) 186 de 1819 PS do WAD (10%). Pre-compilar "todos os shaders dos WADs" nao serve (90%
  nunca desenhados e a receita precisa do estado do draw).
- A259 (`8e2f5bd8`, src/runtime_savedata.c, fora do hash do tradutor): todo save que o jogo abre ou grava (e os que ja
  existem, na 1a montagem) e copiado uma vez para sdmc:/switch/gow3/user/colheita/<WAD>_<camera>/ ("[COLHEITA] checkpoint
  guardado"). Com user/colheita_atual = um desses nomes, toda leitura de save (Carregar) e esse checkpoint e as gravacoes
  vao para user/colheita_lixo/ (os saves do jogador ficam intactos). tools/colheita.py: para cada checkpoint escreve
  colheita_atual, abre o jogo, reconhece as telas por regioes da captura (out/colheita/modelos: menu, dificuldade,
  dialogo; distancia <= 0.5 x >= 10), pula a abertura (B), Carregar, confirma, espera 25 s, anda/rola/ataca/pula por
  --tempo s, captura out/colheita/<nome>.jpg, fecha; progresso em out/colheita/feitos.tsv; colheita_atual volta a "0" no
  fim (Ctrl+C incluso). Teste: 9 saves do usuario -> 7 pontos; Hds500_CamEF02 e Pos900_CamRG30 ok em 113 s cada (30 s de
  jogo), 7 programas novos so no Pos900. Botoes: B = Cross (confirma), A = Circle (volta), Y = Square, X = Triangle.
- Pendente: o AUTOSAVE do console do usuario e dos testes automaticos (luta.sh faz Novo Jogo e grava o AUTOSAVE).

## 2026-12-01 (noite) — sessao do usuario ate o fim do Hades; fork Daedalus
- Sessao A259 47 min sem crash (out/capturas/2026-12-01_hades). Gravador: +17 checkpoints (Hds100/666/675), 24 no total.
  As 6 travadas de 19-43 s foram as 5 capturas L+R+ZL+ZR (quadros 3408, 4942, 12208, 13655, 20392); fora delas pior ~1.5 s.
  185 programas novos; com dk_burst=0 a espera do UAM teve p90 33 s, max 78 s. Heap livre 1201 -> 544 MB = texturas ate o
  orcamento (315/384 MB) e blocos de GPU 741 -> 971 MB (esperado).
- Bug: dk_trace_frame "0" vira {0} (traco no quadro 0); corrigir para "0" = desligado.
- Fork erickmendes22/gow3_android_daedalus_fork: docs parallel_gpu/TAA/upscaler/motion_vectors iguais aos nossos; hooks
  (ator/cheat/orbes) sao trapacas; o unico item de desempenho (walker SRT nativo ARM64) ja temos como planos (log 201).
  Confirma que o jogo reescreve na CPU a saida do skinning por quadro.
- Correntes: teste no Pos900 (ataques Y) com vstable 8/1, vskip 0, vcache 0: correntes ligadas em todos; nao reproduz em
  ataque simples (a captura f25072 era numa animacao do Leviata). Pendente: analisar o trace f25071 do log anterior.
- Colheita rodando: tools/colheita.py --tempo 40 nos 22 pontos restantes (out/colheita/rodada1.log, feitos.tsv).
- Colheita interrompida (a sessao do Claude caiu): so Hds100_CamC10B feito; colheita_atual estava "Hds100_CamHDF30" no
  console e foi posto em "0" (2026-12-02). Retomar com tools/colheita.py --tempo 40 (pula os feitos).

## 2026-12-02 — gargalo de CPU: etapas do quadro (A260) e plano
- Usuario: 360p/540p/720p do inicio ate o Hades = mesmo FPS e ms -> CPU. Corrida dele (out/capturas/2026-12-02_res, A259):
  26 fps medios; nucleos h0 96%, h1 ~20%, h2 ~80%; nas janelas de jogo: main 0.64 nucleo, workers 0.61, brbDriver 0.44,
  thread de GPU ~0.5 (52% ocupada); main = 87.5% codigo do jogo, 12.5% runtime (trava HLE 4.1%, x64_dispatch 3.5%).
- Linha do tempo da GPU: a GPU termina o quadro anterior ~18 ms antes do proximo ser gravado; a thread de GPU espera o
  jogo 12-23 ms/quadro -> nao e GPU. (As amostras do watchdog em 0x1f0875 = espera do jogo pela GPU F-2 em 0x1f07d0, com
  usleep(30), sao das travadas de carregamento: o watchdog so imprime rip em travadas.)
- Quadro do jogo = f_0x1ea670 (~60 chamadas, gerentes por vtable +0x18). 0x1f0930 espera o rotulo F-2
  (*DAT_014b92f0 >= contador-1, escrito por EOP no fim de cada quadro, 0x1f09f0); 0x1f0f00 = FlipArenas.
- A260 (`decb2d6a`, instalada): scripts/frame_stages.py poe gow3_stage(chamada, alvo) antes de cada chamada de f_0x1ea670
  (reaplicar apos regenerar o codigo do jogo); hle_thread.c mede o tempo da main fora do host (bloqueada / pronta sem
  host) e na trava HLE por etapa; [ETAPAS] a cada 300 quadros no gow3.log. MAIN_STACK_DEPTH 8 -> 16.
- Luta Pos050 (A260, bench_luta 150 s, out/capturas/2026-12-02_etapas): quadro 36-42 ms = main rodando 23-27, PRONTA SEM
  HOST 11-14, bloqueada ~1, trava HLE ~0.8. Etapas: 0x1b9240 16-18 ms (7-8 pronta: o parallel-for do mundo), 0x1c5920
  8-9.5 (render; 2.4-3 pronta), 0x15d550 3-4, 0x1539d0 3-3.6, 0x17f0d0 1.1-1.7, 0x1bd950 ~1.
- A/B "h0excl 1 | 0" na mesma luta: 15.18 / 22.79 fps -> o "pronta sem host" e o host 0 rodando jobs do proprio quadro
  (trabalho util). O limite e a CAPACIDADE de CPU nas partes paralelas: workers so nos nucleos 0 e 2 (o 2 dividido com o
  brbDriver ~0.5); folga so no nucleo 1 (~33%), presa porque a thread de GPU (0x2B) preempta o que roda la.
- Codigo recompilado por instrucao (amostras em codigo do jogo, A259 NRO cru): memoria do jogo 37%, embaralhamentos de pista
  (pshufd/shufps -> mov v.s[i] um a um) 6.8%, acessos ao ctx 7.2%, spill na pilha do host 3.8%, contador de giro
  (ldr/add/str em ctx->spin_counter a cada volta de laco) 1.8%. Ganho possivel no recompilador ~8-12% do codigo do jogo.
- Thread de GPU (52% do nucleo 1) espalhada no trabalho por draw que se repete igual todo quadro: gow3_dk_draw 8.5%,
  memmove 5.4, process_pm4 5.0, CachedRangeFor 4.3, BindVertexInputs 4.0, SampleSum 4.0, SrtWalkerRun 3.6, DenseSum 3.5,
  hashtables ~6, ProgramSpec 3.0, BindStageTextures 2.7, Specialization 2.0, GuestTextureDescriptor 2.0, LightCullApply 2.0.

## 2026-12-02 — frente 1: thread de GPU mais leve, audio no nucleo 1 (A261/A262)
- drawfast (atalho do draw repetido, padrao 0) na luta Pos050 (A260): A/B [drawfast 1]=25.15 [drawfast 0]=24.76 fps
  (+1.6%), falhas de audio 67/85. Linha do tempo: GPU "ocupada" mediana 33 ms = intervalo do 1o ao ultimo draw (acompanha
  a gravacao); espera da cerca 0 em 259 de 273 janelas -> a GPU nao segura o quadro.
- Pilhas da thread de GPU (A259, inclusivo do tempo ocupado): GetProgram 18.6 (ProgramSpec 14.5: SrtWalkerRun 4.2,
  Specialization 3.0), BindVertexInputs 18.2 (CachedRangeFor 6.6, UploadShared 2.3, unordered_map do ResolveStream 2.3),
  BindStageTextures 14.5 (GuestTextureDescriptor 7.1, dos quais DenseSum 3.5; unordered_map do ResolveTextureAddress 2.0
  e g_other_reader_now 1.3), BindStageBuffers 9.3, gow3_dk_draw proprio 8.7, process_pm4 proprio 5.0.
- A261 (`60e72d25`): live_cmd "hprio <host> <prio>" (prioridade do host; abaixo de 0x2B o host nao gira ocioso) e
  "afront 0|1" (frentes de acesso direto no ResolveStream, ResolveTextureAddress e no registro de leitores por quadro).
- A261 na Pos050: [drawfast 1; pin brbDriver 1; hprio 1 0x2A]=20.52 fps, 0 falhas de audio vs [... brbDriver 2; hprio 1
  0x2C]=23.83, 204 falhas: o host 1 acima da thread de GPU rouba o nucleo dela (main espera a GPU F-2 em 0x1f0930 3.9 ms
  por quadro). O host 1 roda tambem threads nao fixadas.
- A261b (`f62017b2`): live_cmd "hexcl <mascara>" (h0excl generalizado: hosts so para as threads fixadas neles).
  [... brbDriver 1; hprio 1 0x2A; hexcl 2]=22.41 fps, 0 falhas vs [... brbDriver 2; hprio 1 0x2C; hexcl 0]=23.04, 146
  falhas: com o nucleo 1 so para GPU + audio, -2.7% (era -14%) e audio limpo. Falta aliviar a thread de GPU.
- A262 (`ac3fb43d`): memorias por quadro na thread de GPU, chaves ao vivo: "vmemo 0|1" (entradas de vertices do draw por
  programa + V#s + taxas + contagens; o 2o draw da mesma malha no quadro liga o estado do 1o), "tmemo 0|1" (ligacoes de
  textura por estagio + T#/S#; nunca guarda unidade lida de alvo, imagem de compute ou placeholder), frente de acesso
  direto no g_programs (FindProgram). Linhas "memoria de vertices/texturas" a cada 300 frames; o A/B do abcmd mostra
  "draws X ms/q" por lado (tempo da thread de GPU dentro dos draws por quadro, gpu_gl.c g_gpu_draw_ticks).
- A262 na Pos050: [vmemo 1; tmemo 1; afront 1]=24.57 fps, draws 16.6 ms/quadro vs [tudo 0]=25.18 fps, 17.1 ms/quadro
  (fps no ruido; thread de GPU -3%). tmemo acerta 92% (1592 de 1726 estagios por quadro), mas o custo que sobra e a
  conferencia de cada textura uma vez por quadro (SampleSum/DenseSum). vmemo acertou 1% (pre-passada e passada principal
  usam programas diferentes): removido.
- Perfil da A262 (8 janelas de 30 s, metade com as memorias): thread de GPU 47% ocupada (era 52), memmove 8.1% (copia de
  constantes/vertices para o anel), DenseSum 3.7, SampleSum 3.5, SrtWalkerRun 3.6. Nucleos: thread_gpu ~0.46, main 0.55,
  brbDriver 0.47 (!), workers ~0.45 somados. O audio custa tanto quanto a thread de GPU, no nucleo 2 dos workers.
- brbDriver: ATRAC9 ~27% (RunImdctF32 11.8, UnpackFrame 7.8, at9_frame 2.3, DequantizeSpectra 2.0); codigo do jogo:
  f_0x2a7840 7.4% = reamostrador FIR polifasico de 4 taps (tabela 256 fases em 0x2ee8b0, AVX: cvttps2dq, hadd), f_0x2e56b0
  5.4%, cauda longa de 1-3%.
- A263 (`a3729e02`, instalada): tmemo e afront ligados por padrao, vmemo fora; hprio/hexcl/abcmd com "draws ms/q".
- Luta Pos050: o jogo pede ~10000 decodificacoes ATRAC9/s (~50 por bloco de audio de 5.3 ms); [AUDIO] ajm: 220-300 ms/s
  na thread do jogo (22-30% de um nucleo) numa rodada, ~70 ms/s em outra (varia com os sons em cena). No IMDCT o bloco
  quente (41%) e o laco final de janela/sobreposicao esperando o estado previous (double) de cada voz (~50 vozes: nao
  cabe no cache). O reamostrador f_0x2a7840 compilado ja e NEON de verdade (custo = latencia da busca na tabela).
- Classificacao das amostras do brbDriver no codigo do jogo: load 37.5%, store 21.1, alu 20.8, float/neon 8.8, desvio 8,
  movs de pista so 1.8 (a frente 2 ajuda pouco o audio); main: load 33, store 16.6, desvio 14.5, movs de pista 7.5,
  contador de giro 3.1 (4840 pontos "++ctx->spin_counter" no C do jogo).
- A264 (`adc29526`): live_cmd "ajmq <nucleo> <prio>" (fila de decodificacao do Ajm movida; criada se nao existia).
  A/B [ajmq 1 0x2A; ajmasync 1]=24.82 fps, 3 falhas de audio vs [ajmasync 0]=24.47, 0 falhas (+1.4%, rodada com
  ATRAC9 leve ~70 ms/s); espera media por lote ~440 us, draws da thread de GPU 17.6 vs 16.4 ms/q (preemptada).
- Tipos de memoria do jogo (log [MEM] AllocDirect): 1.9 GB tipo 3 (WC_GARLIC, o pool da GPU, 0x1bb8a00000), 128 MB tipo 0
  (WB_ONION, 0x41c6c00000), blocos de 4 MB tipo 3 (decodificador de video). A265 (`87accaeb`): o tipo guardado por
  mapeamento (x64ctx.c gow3_memory_type_at) e linha "[deko3d] reescritas por pool" (mudancas/conferencias de texturas e
  faixas de vertices em Onion/Garlic/outro) a cada 300 frames: decide se a conferencia por quadro pode pular a Garlic.
- A265 na Pos050 (rodada com ATRAC9 pesado, ~220-250 ms/s): A/B [drawfast 1; ajmq 1 0x2A; ajmasync 1]=25.78 fps, 51 falhas
  de audio vs [drawfast 0; ajmasync 0]=24.24 fps, 185 falhas (+6.4%, audio melhor). Espera media por lote no nucleo 1
  1.1-1.8 ms; draws da thread de GPU 20.7 vs 16.6 ms/q (preemptada pela fila do Ajm).
- Reescritas por pool (A265, luta): faixas de vertices Garlic 0 mudancas em ~250 mil conferencias; "outro" (heap/memoria
  flexivel do motor) 7-8 mil de 23-42 mil por 300 quadros = os vertices dinamicos; Onion 0/0 (o bloco de 128 MB Onion
  nao tem texturas nem vertices). Texturas Garlic: 0/7984 e 74/7139 na luta, 600/600 com video (os blocos de 4 MB do
  decodificador, ja marcados pelo host). => a conferencia por quadro das faixas Garlic poderia ser bem mais espacada;
  texturas Garlic mudam (streaming), manter.
- A266 (`a451b9bb`): drawfast e ATRAC9 no nucleo 1 (fila 0x2A, ajmasync 1) ligados por padrao; sdmc:/switch/gow3/ajm_local
  volta a decodificacao para a thread do jogo.
- Etapas na luta (A265): quadro ~42 ms; main rodando ~28 ms, "pronta sem host" ~12 ms (a maior parte na atualizacao do
  mundo 0x1b9240: 7 ms, a main cede o h0 as workers enquanto espera os trabalhos delas em f_0x1a5e30). Perfil plano na
  main (nenhuma funcao do jogo > 2.5% proprio). Nas workers: f_0x1fbbc0 13% (faixa de profundidade por ladrilho:
  grade de sub-frustums de 4 cantos, f_0x1fb880 monta 6 planos, cada AABB por indice u16 ou bitmask testada pelo
  p-vertice; saida u16 x0,y0,x1,y1 + min/max de profundidade; somas horizontais movhlps/pshufd/addss = movs de pista no
  ARM) e irmas f_0x1fc7c0/f_0x1fcab0/f_0x1fcf30 (~27% das workers no total, tarefa f_0x1ae600 > f_0x1ffc50);
  f_0x214ef0 (26 KB de x86, preparo por objeto visivel: f_0x1fb620 parallel-for > f_0x2dd6b0; usa o outcode
  Cohen-Sutherland f_0x1fb0d0 e rsqrtps) ~19% das workers com as filhas. O recompilador nao modela o arredondamento do
  MXCSR (f_0x1ffc50 pede truncamento): uma versao nativa so precisa bater com o codigo traduzido.
- A266 na Pos050: A/B [drawfast 1; ajmasync 1]=25.01 fps, 74 falhas de audio vs [drawfast 0; ajmasync 0]=24.51, 37 falhas
  (+2.0%; na A265 tinha sido +6.4% com 51 vs 185 falhas). As falhas trocam de lado entre rodadas (rajadas caem no lado
  ativo do A/B a cada 2 s): sem conclusao pelo contador, conferir de ouvido.
- Sessao do usuario na A266 (log out/capturas/2026-12-02_etapas/jogo_usuario_a266_gow3.log, ~20 min): 42 programas
  traduzidos+UAM no console (1.1-4.9 s de UAM cada, rajadas de 4-10 na fila esvaziando em ~10 s, draws esperando
  programa = o "SH" do overlay). Todos com "descritores diferentes dos da traducao". Os 6 compilados na sessao _res
  (2026-12-02_res) foram compilados de novo nesta, e 11 dos 24 da sessao do usuario de 2026-12-01: os registros vao
  para tcache_r2.bin (que cresce: 7, 19, 21, 232, 237 programas) mas a busca nao os aceita. A sessao de Hades de
  2026-12-01 compilou 113 e nenhum se repetiu (essa persistencia funciona). A267 loga o motivo de cada recusa
  ("[deko3d] cache: programa N ... nenhum serviu: leitura/runtime/vazios/spec/modulo").
- A thread do SD so dava fflush no arquivo do ultimo registro e so com a fila vazia: com o log escrito o tempo todo, os
  registros do cache podiam ficar no buffer do FILE e sumir ao fechar pelo HOME. A267: todo arquivo com flush pedido e
  descarregado quando a fila esvazia ou a cada 1 s.
- As "capturas" do usuario foram o combo L+R+ZL+ZR (rtdump + rastro do quadro): f28937 (agua com feixe branco, 584
  draws) e f31138 (bau em Hades, 1901 draws); o album do SD esta vazio (capturas do sistema na memoria interna).
  Hades: GPU 44-48 ms (passada principal 25 ms com 463 draws a 960x544; apresentacao 15 ms esperando o vsync seguinte).
- A267 (`3904bf02`): f_0x1fbbc0 nativa (switch/source/native_tiles.c, gancho em scripts/game_hooks.py), live_cmd
  "ntiles 0|1|2" (2 = as duas, bytes comparados, "[NATIVO]" no log a cada 20 s).
- A267b (`c5b64946`): o laco das caixas em NEON (caixas transpostas uma vez por chamada, 4 por vez, saida no primeiro
  plano que rejeita as 4; mesmas operacoes por pista). Verificacao na luta (ntiles 2): 15347 chamadas comparadas,
  0 divergentes (as 3751 da primeira A267 eram da comparacao: os 16 bytes apos a ultima entrada so sao escritos quando
  o ultimo ladrilho fica vazio); nativa ~240 us/chamada contra ~1020 us da traduzida (4.2x; a primeira A267 escalar
  era 880 us). A/B na Pos050: [ntiles 1]=26.06 fps, [ntiles 0]=25.35 (+2.8%), draws 22.1 vs 22.8 ms/q.
  Falhas de audio 168 vs 86: a mesma proporcao 2:1 do lado A apareceu na A266 com outro comando, logo e do A/B, nao do
  comando. tools/teste_etapas.py: o sys-botbase atende uma conexao por vez (instalar antes de conectar) e o log aberto
  pelo jogo nao pode ser lido (fechar o jogo antes de buscar).
- Jogatina do usuario na A267b (2026-12-02, ate o 2o mini chefe; log out/capturas/2026-12-02_jogo/): 30 programas
  criados, 29 com registros da chave recusados, todos por spec ("leitura/runtime/modulo" 0). Causa: o 1o programa de uma
  chave e traduzido 70 ms-2 s apos o draw e le descritores que o jogo ja reescreveu; o registro vai com uma spec que
  nenhum draw pede (dos 20 gravados na sessao, ~9 assim: 377, 378, 379, 380, 381, 470, 472, 663, 666, 667). A variante
  com os descritores do draw e compilada de novo (2 compilacoes por shader) e so ela serve na sessao seguinte; nas
  anteriores se perdia (flush, corrigido na A267): PS d6e58f1f tinha 4 registros inuteis, um por sessao, e so agora o
  certo (6ee160e13eb7025d). tcache_r2.bin: 289 registros, 152 chaves.
  Proposta A268: em TryCachedProgram a recusa ja calcula as palavras deste draw com o walker do registro
  (ProgramSpec -> RefreshFlatBuf): guardar flat[0..1] + palavras do fetch e passar ao job do 1o programa (SnapshotScope,
  o mesmo das variantes) -> traducao com os descritores do draw, 1 compilacao, registro util.
- Capturas do usuario (rtdump A266, copiadas por MTP para Games/gow3_capturas/rtdump_a266, PNGs em png_a266):
  f28938 agua: feixe branco vertical do topo ate o ombro do Kratos so no alvo final 1f04ff8000 (no HDR 1f05ff0000 nao
  ha feixe; ha um ponto branco na base); alvo 1f0e8d0000 960x544 todo branco nos dois quadros. f31139 bau (Hades):
  brilhos vermelhos como barras horizontais esticadas. Os dois parecem quads de efeito esticados; investigar os draws.
- Camera trocando de posicao no 2o mini chefe: f_0x1fbbc0 so e chamada por 0x1fcf30 (com 0x1fc7c0/0x1fcab0, modulo de
  ladrilhos/visibilidade), nao pela camera. Teste: live_cmd.txt "ntiles 2" deixado no SD (jogo usa a traduzida e compara).
- A268 (`5509cf1d`): MissSnapshot em TryCachedProgram (palavras do draw andadas com as infos do 1o registro que chegou
  ao ProgramSpec + palavras do fetch) passadas ao job do 1o programa (job->snapshot, job->miss_snapshot); live_cmd
  "missnap 0|1"; log "[deko3d] A268: programa N traduzido com os descritores do draw ... X com a spec do draw, Y
  diferentes". ATENCAO: o renderer e a lib CMake switch/gpulib/build (libgow3shader.a), nao recompilada pelo make de
  switch/: `podman ... -w /w/switch/gpulib/build ... make` antes do make do NRO (o 1o NRO "A268" ef6ef9d8 nao tinha a
  mudanca). Testes Hds675_CamBGSpawnR, Pos300_CamOA75 (22 criados: 4 primeiros com descritores velhos, sem a A268),
  Pos350_CamAT20A, Pos400_CamGN11: rodam normal; o caso da A268 nao apareceu nos 3 com ela. Validar na jogatina.
- Jogatina do usuario na A268 (2026-12-02, POS050 -> POS600, 765 s, com "ntiles 2"; log
  out/capturas/2026-12-02_jogo2/jogo_a268_gow3.log): f_0x1fbbc0 comparada 126297 vezes, 0 divergentes (nativa 257 us,
  traduzida 984 us por chamada) => a camera NAO e a funcao de ladrilhos. Usuario: a camera do 2o mini chefe (luta do
  POS400, R_POSHORSE10) ainda muda de posicao em saltos, sem transicao; FPS estavel nesse trecho (28-30, pior quadro
  < 125 ms quase sempre) => nao sao travadas. HLE de matematica conferido (_FSin pela tabela do hle_libc com qoff;
  powf/expf/atan2f diretos; rcpfast trata 0/inf). Proximo: comparar com um video do PS4 dessa luta; se o original e
  fluido, rodada "modo seguro" (drawfast 0, tmemo 0, afront 0, rcpfast 0, jobq 0) na mesma luta e bisseccao.
- A268 na jogatina: 7 programas traduzidos com a copia dos descritores do draw (programas 349-352, 585, 621, 624), 5 com a
  spec do draw e 2 ainda diferentes (621, 624: a copia nao cobre tudo o que entra na spec). Usuario: no Monte Olimpo os 6
  "SH" sumiram rapido (antes ficavam um tempo).
- Discord: "a resolucao nao muda o desempenho" => sugeriram PGO e DRS. PGO ja testado (Makefile PGO=gen/use, sem ganho
  medivel em 2026-11-18/19); DRS feito e abandonado (A191-A193) e 405/477/540 linhas dao o mesmo FPS (limite e a CPU).
- Usuario conferiu videos do PS4: no original a camera acompanha o Kratos suave; aqui ela "salta para a posicao", quase
  imperceptivel. Causa provavel (f_0x1ef9e0): o passo do motor e variavel (+0x3cdcc0 = 1): cada quadro avanca o tempo
  que o ANTERIOR levou (TSC +0x1a77f40, em quadros de 59.94, 1 a 4); dt em +0x3cdca0. Com o jogo a ~27 fps, ~11% dos
  quadros avancam 3 passos entre os de 2 => salto de 50% no movimento uma vez por segundo, defasado de 1 quadro da tela.
  O motor tem media propria: +0x1a77f34 = 1/2/3 => dt = media dos ultimos 8/15/30 passos (4 = passo fixo 2/59.94);
  ninguem escreve esse int (0 = sem media).
- A269 (`a2cf49bc`, instalada): hle_gnm.c conta por flip o passo medido e o aplicado ("[MOTOR] 300 quadros: passo medido
  1:a 2:b 3:c 4+:d; aplicado ...; N trocas de 1 quadro ou mais (maior X); suavizacao S") e live_cmd "passo 0-3" grava
  +0x1a77f34 (pedido guardado e aplicado no proximo flip, vale antes de a imagem carregar); main.c gow3_image_base().
- A269 na Pos400_CamGN11 (100 s cada, out/capturas/2026-12-02_a269/): passo 0 = 10-13 trocas de >= 1 quadro por 300
  (aplicado 2:263 3:33), 27.36 fps; passo 1 = 0 trocas (maior 0.22-0.33, aplicado 2:300), 27.31 fps. live_cmd "passo 1"
  deixado no SD para a jogatina do usuario na luta do 2o mini chefe (POS400). Se aprovar: ini/menu e padrao.
- Jogatina A269 com "passo 1" (out/capturas/2026-12-02_jogo3/): camera do POS400 continua saltando => nao e o passo.
  Usuario: acontece ao andar para a direita/esquerda ate a borda do enquadramento: a camera vai de uma vez (no PS4
  acompanha suave). Descartados: MXCSR (so f_0x1ffc50 e o FTZ|DAZ do audio em f_0x282760 usam ldmxcsr), flags de
  compilacao (sem fast-math, -ffp-contract=off), analogico (linear). Proximo teste deixado no SD: "modo seguro" no
  live_cmd (ntiles 0, rcpfast 0, jobq 0, semalock 1, audiolock 1, lattice 0, passo 0, drawfast 0, tmemo 0, afront 0)
  + arquivo workers_todos_hosts (REMOVER depois). Se ficar suave: bisseccao; se nao: problema antigo da traducao ->
  medir a camera (matriz de vista) por quadro e automatizar com setStick do sys-botbase.
- Modo seguro na luta (out/capturas/2026-12-02_jogo4/jogo_seguro_gow3.log, todos os [CMD] aplicados + workers em todos os
  hosts): camera CONTINUA saltando => nao e otimizacao nossa; problema mais antigo da traducao (ou do ambiente).
  workers_todos_hosts removido (sys-botbase "fileDelete <path>" funciona; "deleteFile" nao existe).
- Gerenciador de camera: f_0xc0020 (inicio do modo foto, "PhotoMode_Cam") le a camera ativa em
  *(*(IMG+0x44bf68)+0x10); matriz 4x4 dela em +0x40 (ou a copia em +0x90 quando o short em +0x80 != -1, recalculada
  por f_0x17a920 se +0x88 != contador global 0x3cd7f8); **(cam+0x138) = campo de visao. O modo foto grava
  *(short*)(mgr+2)=4 e *(mgr+8)=sua camera. f_0x1a99f0 monta a mensagem "RCM_%s" (tipo 9).
- A270 (camera, aprovada pelo usuario): switch/source/camera_diag.c chamado a cada flip (hle_gnm.c step_stats): camera
  ativa *(*(IMG+0x44bf68)+0x10), posicao = linha 3 da matriz (+0x40, ou +0x90 com short +0x80 != -1), Kratos =
  *(*(IMG+0x44c098)+0x18)+0xa0. Log "[CAMERA] 300 quadros: andou media/max, N picos (>= 3x os vizinhos), trocas de
  camera; Kratos ...". live_cmd "camlog 1|0" grava sdmc:/switch/gow3/camlog.bin (56 bytes/quadro, tools/camlog.py).
  Vigia (so em `make STRICT=1 WATCH=1`, x64ctx.h X64_MEM_WATCH): live_cmd "vigia cam <off hex> <len>" / "vigia 0x<addr>
  <len>" / "vigia 0": todo acesso traduzido na faixa contado por RVA x86; mudanca dos bytes creditada ao acesso anterior
  (o store); "[VIGIA]" a cada 300 quadros. tools/camera_teste.py <checkpoint> <rodadas> <nro|-> <tag>: carrega o
  checkpoint, camlog 1 (+ CMDS), anda esquerda/direita com setStick (cheio e meio), busca gow3.log e camlog.bin.
  Obs.: na build normal X64_ADDR nao checa nada (X64_STRICT_MEM so com STRICT=1); mexer no x64ctx.h recompila tudo.
- A270 resultados (Pos400_CamGN11, tools/camera_teste.py, 4 rodadas esquerda/direita): a camera LOGICA esta correta.
  Vigia (A270w 02abeeea, `make STRICT=1 WATCH=1` gera gow3_switch_strict.nro): a matriz da camera (+0x40) e escrita
  por 0x3f178..0x3f19f (f_0x3f070, copia de mgr+0xb0); mgr = f_0x3e500 mistura a lista +0x160 (no +0x20, peso +0x28)
  e a fila de transicao +0x170 (tempo +0x30 / duracao +0x2c, passo pelo canal dt 0x3cdcb8). Na luta: dois pares de
  cameras (A: flags 0x1a3d8080, B: 0x1a3da080, ambos f_0x46500), transicao A->B 1,65 s e B->A 3 s, pesos indo a zero
  sem salto. Suavizacao em f_0x49ef0/f_0x4a0d0: fator = expf(_FLog(k)*dt*60) (independente do fps), pulada enquanto
  no+0x110 != 0 (contador decrementado em f_0x45d10). _FSin/_FLog/expf/atanf conferidos (hle_libc/x64ctx): corretos.
  camlog 160 bytes/quadro (FOV, lista, parametros do no 0 +0xa0..+0xc4, flags, fila). Sem saltos de 1 quadro alem dos
  do proprio Kratos; FOV muda < 0.02/quadro.
- Causa provavel da "camera trocando de posicao": ritmo de apresentacao. Na luta a 540p a GPU leva ~35 ms (render espera
  ~11 ms pela cerca, o jogo nunca espera): 28,5 fps sob limite de 30 => um quadro de 50 ms a cada ~0,7 s. E mesmo a 30
  travados o dt medido pelo motor varia (desvio 0,2 quadro; muda 12% em media de um quadro ao seguinte, p90 26%), e cada
  imagem mostra uma quantidade diferente de movimento. Motion blur desligado por padrao (log 154).
  Testes: dk_dinamica "432 540" => 30,0 fps / 33,3 ms estaveis (fica em 432); tremido de alta frequencia (deslocamento vs
  media dos vizinhos, mediana): 540p dt medido camera 9,5% Kratos 11,6%; 432p dinamica dt medido 11,1%/12,5%;
  432p dinamica + passo 4 (dt fixo 2/taxa, modo do proprio motor) 3,6%/4,3%. A270d (42613de8): live_cmd "passo 4"
  aceito. +0x1a77f34 so e lido por f_0x1ef9e0 (persiste). Deixado no SD para o usuario testar: A270d, dk_dinamica
  "432 540", live_cmd "passo 4".
- A270d no jogo do usuario (log out/capturas/2026-12-02_jogo5): INJOGAVEL com dk_dinamica "432 540": menu todo piscando,
  na gameplay "um quadro menor que o outro" e piscando. So 2 trocas de resolucao (432->468->432): o defeito e renderizar
  abaixo de 540 (escala 0.40), nao a oscilacao. Provavel: cadeias de desfoque/bloom/composicao com alvos de tamanho fixo
  (ver nota do fundo das opcoes: 512x288/256x192/128x128; piramide 480x270/240x135 do A255) misturadas com alvos
  escalados. Nos meus testes so olhei numeros e 1 captura por teste (escura, sem bloom vs a 540 clara): faltou conferir
  menu e quadros seguidos. dk_dinamica removido do SD; o jogo volta a 540 fixo (A270d = A269 + diagnosticos + passo 4).
  Resolucao dinamica abaixo da escala fixa NAO deve ser usada ate a renderizacao fora de 540 ser corrigida.
- Luta POS400 a 540p, A270d, passo 4, quadromedido (cam6): 28,0-28,2 fps, GPU 36 ms. Quadro medido: EQUAL sobre a
  pre-passada 22,3 ms (650 draws, 529 mil vertices, so 408 mil amostras; 263 draws sem amostra 5,2 ms; a pre-passada
  com os mesmos vertices 2,2 ms) => VS da passada principal (56 regs, lacos de luz por vertice); tela cheia 8,5 ms
  (prog 50 3,24, 51 0,83, 52 0,42, 86 0,95, 54/4/59 ~0,55 cada). lightcull aqui corta pouco: 645 draws com o bloco,
  164 cortados, 234 com esqueleto; luzes por draw 17,4 -> 15,1; voltas por vertice 35,4 -> 33,2. Oclusao: EQUAL 636,
  sem medida 576, 52 pulados. cam7 (+ bloom 0): 30,0 fps nas janelas estaveis, GPU 33,3 ms (no limite).
  Os picos de 500-700 ms nos testes sao o flush do camlog.bin (655 KB no SD dentro do flip): so com camlog ligado.
- A270e (`0e8538d0`): copia do eqlights com 4 KB (antes 256 B). ATENCAO: "eqlights 1" zera os lacos (cam8/cam9 com
  "eqlights 0" nao mediram nada). cam11 (luta POS400, eqlights 1): EQUAL 22 -> 5,2 ms => os lacos de luz por vertice
  custam ~16-17 ms dos ~36 ms de GPU nesta luta (alvo do plano A).
- A271 diagnostico: live "occldump N" (N quadros seguidos de draws indexados com a chave da oclusao: P pre-passada,
  E EQUAL, O outro teste, N sem profundidade -> sdmc:/switch/gow3/occldump.txt; o jogo apresenta 2x seguidas as vezes:
  quadro vazio nao conta). Na luta: a pre-passada do quadro N+1 comeca ANTES do present do N (~455 dos ~500 draws ficam
  no fim do quadro do renderer anterior; sequencia "P x40, E x496, O..., P x453 | present"). BeginFrame limpava o mapa:
  ~90% dos EQUAL "sem medida" (occlkey 0 nao mudava nada). Hades (Hds675_CamBGSpawnR): pre-passada inteira no mesmo
  quadro na maioria dos quadros (o corte aparece as vezes).
- A271e (`3e58e812`, instalada): oclusao atravessando o present. Duas tabelas (quadro atual e anterior); entrada
  {fim, geracao da pre-passada, serial do quadro}; geracao +1 no primeiro draw que escreve profundidade depois de um
  EQUAL (tambem em quadro sem medida); o EQUAL so usa medida da mesma geracao e com idade <= 2 quadros; medida de
  geracao velha e substituida; mesma chave dos dois lados do present = ambigua. Relatorios em 4 regioes em anel (uma
  por quadro do renderer; reset das distintas antes de reusar; g_occl_cond leva regiao << 16 | fim). Linha da oclusao
  ganhou "so de outro quadro do jogo" e "medidos antes do present".
  Luta POS400: condicionados 59 -> ~570 por frame, pulados pela GPU 51 -> ~240. Sem limite (fpscap 0, passo medido):
  A270e 26-28 fps / GPU ~35,3 ms -> A271e 32,6-33,9 fps / GPU ~29,2-30,4 ms. Travado em 30 com bloom ligado (antes
  28,0-28,2). Hades: igual (ambiguos 161 nos dois, ~31 fps).
- live "occlcheck 1" (nada pulado; cada EQUAL que seria condicionado e medido e conferido na cerca): ~3% dos que seriam
  pulados tem 1-33 amostras (sempre os mesmos objetos, no mesmo quadro e antes do present; tileflush 4 nao muda).
  Com dk_bias_equal 0: ~0,5% (programas 129/121/148/143). Causa: o EQUAL e emulado como LEQUAL com bias -16 (o VS
  principal e outra traducao, sem precise) -> objeto 100% escondido na pre-passada ganha pixels de contato pela folga.
  No PS4 (EQUAL exato, mesma posicao) esses draws nao deixam pixel: pular e a imagem original. "occllearn 1"
  (experimento, padrao 0): 1/16 das chaves por quadro medidas, chave com amostras bloqueada; reduz mas bloqueia ~165
  draws/frame (desnecessario pela causa acima).
- Jogatina do usuario na A271e com "passo 4" (2026-12-02, 5 min, log out/capturas/2026-12-02_jogo6/jogo_a271e_gow3.log):
  "a velocidade do jogo foi reduzida". t=70-130 s a 19,5-26 fps: com o passo fixo de 2 quadros o jogo anda a 65-87%
  da velocidade. "passo 4" NAO serve como padrao; fila trocada por "passo 0" (o padrao do jogo).
- Jogatina do usuario na A271e com passo 0 (2026-12-02, 34 min, Hds690 -> Hds500/530/100 -> Bas100/200; log
  out/capturas/2026-12-02_jogo7/jogo_a271e_gow3.log): velocidade ok; "a camera ainda ocorre"; "muito carregamento de SH";
  bloom desligado pelo menu (gow3_nx.ini bloom=0). 99 programas traduzidos (1900 do cache); UAM mediana 1,6 s, p90 4,8 s
  (137 s no total); rajadas de 42,7 s e 67 s. SD com dk_burst=0 (ajudantes desligados desde a A258b, que congelou ~27 s).
  Pior janela (t=1543-1613 s, 12-20 fps): cena de 1600-2000 draws/frame (thread principal 25-34 ms) + traducao/UAM com
  ~90% do nucleo 3 -> jogo "pronto sem host" 14-18 ms (normal ~4); a GPU so esperava a gravacao (48-87 ms). Fila vazia ->
  30 fps na hora.
- Bloom desligado por padrao no codigo (settings.c, x64ctx.c g_gfx_bloom = 0): vale para gow3_nx.ini novo.

## 2026-12-03 — preditor de variantes: o contrato dos dados do jogo (A274)

Pedido do usuario: areas novas injogaveis por compilacao de shader; "criar a solucao que nao existe", tudo gerado por
script a partir da dump (nada do jogo distribuido). Pendencias reclassificadas em docs/switch/PENDENCIAS_2026-12-03.md (hoje docs/switch/PENDENCIAS.md).

- Diagnostico (livro do console 2026-12-03_jogo8, 3170 programas reais): 94,3% chave+spec no cache distribuido; 2,2%
  chave com outra spec; 3,4% PS que o livro de receitas do GOW3rehooked nunca viu (WADs: 27206 PS, receitas ~11400).
- tools/aot/contrato.{h,cpp} (porte do shader_catalog/shader_contract do GOW3rehooked, GPL-2.0+): le tecnicas 0x770001,
  materiais 0x560001, DDS 0xd0001, modelos 0x520001 e as tabelas do EBOOT; gera uma linha de receita por configuracao
  (PSIN, COL, CTEX slot:tipo/dfmt/nfmt/flags, CVTX slot:word3, RFETCH, CPATH caminho classe). `gow3_aot contrato
  <eboot.bin> <pasta WAD> <saida.tsv>` (2m20 no PC, I/O). Integrado ao preload do PC e ao [Y] do console (mesma
  varredura; eboot.bin na raiz do jogo; work/contrato.tsv; sem ele a varredura e refeita; receitas opcionais).
- aot_main.cpp: DefaultImage/DefaultSampler/DefaultBuffer marcam o slot de API (T# base 0x7A00xx, S# word3 0xA0x, V#
  base 0x7B0k xx); ApplyContract acha o slot de cada recurso da traducao pela marca. Precisou do walker de SRT ler a
  memoria da ferramenta: xbyak_interp.cpp gow3_walker_tool_memory (Readable(); so a ferramenta liga, Validate). Antes a
  passada 1 tinha zeros alem dos 16 registradores (heap do PC acima de 2^40; no console fora do guest). Depuracao:
  AOT_CONTRACT_DEBUG=1 (CSLOTS, CINGR), =2 (CINGR de toda linha); CONTRATO_ORIGEM=1 (semantica/origem no CTEX).
- Regra nova no renderer (gow3_render_dk.cpp UboMask, live "uboempty 0|1"): buffer VAZIO tambem e UBO (liga o bloco
  zero; toda leitura da zero, como o SSBO vazio). O jogo deixa o buffer 2 do VS (linhas de 48 B) vazio em ~4% dos
  draws dos MESMOS programas (39 de 281 VS nos dois estados): cada um era uma variante que nenhum preditor acerta.
  158 specs do livro mudam; o cache novo ja sai com a regra.
- Regras aprendidas do livro (na contrato.cpp, com os numeros): alvos (so profundidade e RG16F 0x574 no passe;
  translucido tambem com 2o alvo ligado sem export 0xa0a04; PS de 2 MRTs com so o MRT 0 ligado, formato da classe);
  flipbook (varias texturas na mesma semantica) sem degamma; passe: GenericSampler0-6/EffectSampler0 nos modos
  nenhum/degamma/degamma+unnorm (43 de 50 uniformes); stride dos V# de constante pelo slot (c=16, VS r1=64, r0=48;
  o indice na traducao muda: "c0 r1 s" e "r1 c0 r0 s"); malha rigida (sem streams 8/10 de osso).
- Cobertura dos 3170 (spec refeita pela ferramenta atual):
  contrato v1 sozinho 88,8% (106 de 109 dos PS nunca vistos, exatos); v1 + cache distribuido 98,0%;
  com a regra do UBO vazio: distribuido 95,3%, contrato v1 92,4%, uniao 99,05%;
  regeneracao completa SEM receitas proprias (o que o publico tera: receitas GOW3rehooked + contrato v1) 98,0%,
  + contrato v2 98,3%; contrato v2 sozinho 95,4% (28148 programas, 270 MB, 7 min no PC).
- Aberto: formato real do stream da malha (~35 casos: cor half3->unorm8x4, posicao float3->half4/float2; a entrada
  de 12 bytes do stream ainda nao decodificada: byte 4 offset no vertice, 5 semantica, 6/7 ?); programas do EBOOT
  (passes de pos) fora dos WADs; ~7 passes com modos mistos.
- NRO A274 fd7293f9 no SD (backup do A273 2eb630d3 em out/capturas/2026-12-03_a274/). Teste visual Hds500 (colheita,
  40 s): 30 fps 540p, imagem normal, menu reconhecido pelos modelos, 0 traduzidos (tudo do cache).
- Contrato v3 (malha rigida, MRT 0 sozinho): sozinho 96,8% (3070 de 3170; 35577 programas, 347 MB, 8 min no PC);
  receitas GOW3rehooked + contrato v3 (o caso publico) 99,05%. Cache final para o SD do usuario (receitas + contrato v3
  + livro/receitas proprias): Games/gow3_capturas/contrato/final, 80254 programas, 699 MB (tcache 579 MB, pack 154 MB).
- [Y] do console: lista de programas refeita apaga as marcas parte_k/feito (senao pularia blocos e juntaria programas
  da lista velha). NRO A274b 0f7bd401 no SD.

## 2026-12-03 (noite) — [Y] no console com o contrato; vazamentos da ferramenta e do UAM (A274b/A274c)

- [Y] no console (A274b 0f7bd401): a varredura imprime a linha do contrato (408 WADs, 35982 programas, 286 s); lista de
  97536 programas em 196 blocos (receitas + contrato + 6466 proprios), 0,03 s cada (~50 min). Cancelado no bloco 81:
  heap livre 3086 -> 1867 MB, caindo ~29 MB a cada mil programas (a lista inteira precisaria de ~2,8 GB). Antes do
  contrato (56k programas) a mesma perda cabia.
- Causa 1, o walker de SRT: toda traducao grava o bytecode do walker no gerador unico (g_srt_codegen, blocos de 4 MB
  que so cresciam) e ganha um plano em g_plans (chave: endereco do walker). Na ferramenta o walker so serve durante o
  programa. Correcao (fora do hash do tradutor): xbyak.h CodeGenerator::rewind e gow3_instance; xbyak_interp.cpp
  gow3_walker_code_blocks/gow3_walker_rewind (limpa g_plans junto, os enderecos voltam a ser usados); aot_main.cpp
  WalkerHold por programa (com 3+ blocos, o proximo programa espera os em andamento e esquece tudo) e rewind depois dos
  workers ("walkers esquecidos N vezes" no log).
- Causa 2, o UAM (third_party/uam, ~7-15 KB por modulo compilado, tambem no jogo a cada compilacao): DekoCompiler nao
  liberava m_info.bin.code/relocData/fixupData/syms (o nouveau libera com o programa); glsl_program_free nao liberava o
  gl_linked_shader (rzalloc sem pai, com toda a IR), a lista de parametros (calloc) nem o UniformHash (new).
- Medida no PC (gow3_aot paralelo, caminho do [Y], 3 threads; AOT_MEMLOG=1 imprime o heap vivo por bloco, AOT_SEM_UAM=1
  pula o UAM so para medir): antes ~4,4 MB vivos a mais por bloco de 500; so o walker ~4,4 (o walker pesava no RSS);
  + codigo do nouveau 3,7; + frontend 0,4 MB/bloco (= sem UAM: os conjuntos de deduplicacao), ~75 MB no jogo inteiro.
- Saida identica: 4725 modulos DKSH em comum com o binario antigo, todos iguais byte a byte; 15982 registros com
  chave, spec e hashes de modulo iguais (o resto do registro tem enderecos do host, que mudam a cada execucao e o
  carregador zera). Hash do tradutor inalterado (0x18da39f9f9fa9080): o cache final de 699 MB continua valendo.
- Ao refazer a lista, as marcas parte_k/feito sao apagadas (A274b). Log do [Y]: "N de M, X s cada, heap H MB".
- NRO A274c dad58a08 (out/capturas/2026-12-03_a274/); NAO foi para o SD: o console parou de responder (repouso).
  No SD: A274b 0f7bd401 e precompilado/work com 81 de 196 blocos (continua de onde parou).

## 2026-12-04 — erro ao iniciar depois do [Y] (A274b): o vazamento previsto

- O usuario rodou o [Y] inteiro com a A274b (sem a correcao A274c): pronto em 26,6 min, 81222 programas, 31536
  modulos, 713 MB; instalado (anteriores em .antigo). Heap livre 3086 -> 2128 MB. O jogo comeca no mesmo processo:
  1096 MB livres aos 10 s (partida normal: 2033), "sem memoria para texturas do jogo" aos ~27 s e [CRASH] Other
  desc=0x101 far=0x53f00f000 (faixa sob demanda do guest sem memoria para mapear) aos 29 s, ainda na abertura.
- A274c dad58a08 instalada. Teste Hds500 (colheita, 60 s, processo novo, cache do [Y]): "cache AOT: 81222 programas em
  31574 chaves", heap 2036 MB aos 10 s, 30 fps, imagem normal; 1 programa traduzido na hora (A268, copia do registro
  com outra spec: vs 1ae5cf0dc13e9c59 ps 776a55ee204568d0 alvos 0xa0a94; ja foi para receitas_proprias.tsv).
- O heap do [Y] com a A274c no console ainda nao foi medido (so no PC); o log agora traz "heap H MB" a cada 100.
- Sessao do usuario 2026-12-04 com A274c + cache do [Y] (337 s, BAS200 -> BAS400, base do Olimpo, ja jogada em 02/12):
  sem crash (crash.txt e o de antes); 700 programas, todos do cache, 0 traduzidos, 0 draws esperando; heap 2036 MB aos
  10 s, ~780 MB depois de carregar o BAS400 e estavel ate o fim. Picos: 779 ms na tela de carregamento do BAS400,
  818 ms ~155 s (entrada da area: 80 -> 647 programas carregados do cache, texturas; thread de traducao 36%);
  21-22 fps aos 130/170 s com GPU 57-69 ms (744 draws/quadro).
- Livro do console: 1047 programas novos desde o jogo8 (specs refeitas no PC, Games/.../contrato/tn, script
  contrato/cob_idx.py): cache antigo 95,3%, contrato sozinho (pre3) 97,6%, cache final 99,7% (3 so chave). Dos 49
  fora do cache antigo, o contrato sozinho cobre 46.
- 2026-12-04 21h: cache novo no SD (pedido do usuario: apagar todos os caches e enviar o novo). Ferramenta x86 refeita
  com A274c; preload com receitas + contrato + livro_proprio/receitas_proprias/ingredientes do console de hoje +
  receitas_proprias_antigas: 81222 programas, 31547 modulos, 713 MB (Games/.../contrato/final2, md5.txt); cobre os
  1047 programas recentes do livro (o final de 03/12: 1044). Apagados pelo DBI: os 4 do cache, os .antigo,
  tcache_r2.bin(.antigo), precompilado/ e dksh/ (17017 modulos soltos; o DBI travou no meio uma vez e terminou na 2a
  tentativa, ~17 min). Mantidos: livro_proprio, receitas_proprias, ingredientes, recipes-hash2-aes. md5 dos 4 lidos
  de volta pelo MTP: iguais. NRO no SD: A274c dad58a08.
- TESTE DO PREDITOR (2026-12-04, usuario, A274c + cache final2): 26 min, BAS400 -> BAS450 (t=401 s) -> BAS475/425
  (872 s) -> morte do Helios -> BAS500/510/600/800 (1002-1042 s). BAS425..BAS800 nunca apareceram em nenhum log
  anterior (areas ineditas no port). Resultado: 0 programas traduzidos na hora, 0 draws esperando programa, fila de
  compilacao 0 o tempo todo (1300+ programas, todos do cache). Sem crash (crash.txt antigo). Picos de 0,9-1,4 s nas
  telas de carregamento (BAS400 ~45 s, cinematica do Helios ~1005 s) e 1 numa cena de 1657 draws (~790 s: submit 33 ms,
  GPU 41 ms). Heap 2036 -> 320 MB em ~1100 s (cada area nova carregada), estavel em 320 MB ate o fim; 6 texturas
  adiadas por falta de espaco. dksh_pack.bin +31 KB (modulos compilados no jogo, sem traducao).
- SEGUNDA SESSAO DO PREDITOR (2026-12-06, usuario, A274c + final2; logs em out/capturas/2026-12-06_cutscene). Console
  agora em <IP do console> (DHCP mudou). 1433 s, BAS500 -> BAS800 -> ICA100..ICA325 -> CAV100 -> POS975 -> OLY100/115/
  210/205/220/225 + HERMES (todas ineditas). Sem crash (crash.txt antigo). 1189 programas, 4 traduzidos na hora, todos
  aos ~862 s no CAV100 (frames 25483-25494): A268, chave no cache com 1 registro de outra spec (gravado 1eac9dfb9ed5f7d3
  -> draw 92a13235e761127f, progs 904/907; f5d0f1f97e33d3c9 -> cf0a649f18ecfeb7, 905/906; PS orb 3abc75cf, cc193f0c,
  d6145661, 9ecf35e8); 525 draws pulados em ~0,4 s (jogo, nao cutscene). Prever essas 2 specs no contrato = pendencia.
  Cutscene do Hermes (OLY210, HERMESRUN-HERMESINTROPILLARFALL ~1080 s): 471 ms aos 1079 s (FLAMEINT + carga do HERMES,
  heap 308 -> 258), 537 ms aos 1099 s, depois ~13 s a 16-22 fps (1900 draws/quadro, GPU 45-62 ms); 1113-1125 s: 58
  draws/quadro, camera e Kratos parados, passo medido 1 em 238 de 300 quadros a 30 fps (o relogio do motor a metade?),
  ate o usuario apertar + (~1122 s); a perseguicao comeca em seguida (picos 222/296 ms). Orcamento de texturas cheio
  aos ~1102 s (383/384 MB): despejadas 136 -> 809 em 40 s, 2 adiadas. Passo 1 em 40-60% dos quadros tambem no ICA250
  (220-331 s, jogo a 30 fps): conferir se o passo medido vale fora do jogo normal antes de concluir camera lenta.
  MEMORIA: heap livre 2290 -> 247 MB (estavel em ~250 de 1122 s ate o fim). Sem vazamento nosso: livre + memoria do
  jogo sob demanda + blocos do renderer + tcache = ~2,9 GB do inicio ao fim (o resto cresce ~80 MB em 24 min). Memoria
  do jogo sob demanda (faixas de 2 MB mapeadas na 1a escrita, nunca devolvidas): 686 (30 s) -> 1076 (40 s) -> 1202
  (180 s) -> 1470 (481 s, CAV100) -> 1582 MB (1082 s, Hermes). Renderer 724 -> 1049 MB: fixo ~575 (cache de vertices
  336, anel de upload 2 x 80 com pico de uso 11 MB por quadro nas duas sessoes, codigo 48 de que 14,6 usados, comandos
  16), texturas 400 (pool no orcamento), alvos 62. Video Arena do jogo: base +0x14b92e8 e tamanho +0x3cd918 criados
  em f_0x1a0980; descritor {base, tamanho} em 0x1a780b8 (f_0x1f0b80), lido por f_0x18cb50/18cbe0/18cd20/18cdc0/18d0c0/
  18e800 e f_0x1ea380 (FUN_0018f350(base)).
- A CUTSCENE BRANCA (usuario, 2026-12-06: "na ultima cutscene ficou tudo branco"; o resto que relatei ele nao percebeu)
  = o video pre-renderizado FLAMEINT (CINEMATICS/FLAMEINT.XVAG/.BSF/.TXT, entrada do Olimpo, ~1072-1125 s; relogio do
  video 31,8 s aos ~1100 s). Decodificado a 30 quadros/s no NVDEC e desenhado (programa 60, 255 draws em 300 frames),
  entao NAO e o bug do A248 (desenho do video reprovado pelo teste de profundidade). No mesmo quadro: programa 500 (PS
  orb 9009c1f219f5dfbd, generico, tambem no jogo do ICA250 e no BAS do dia 04) 1 por quadro, 61 e 62 (legenda). O
  log nao diz qual draw deixa branco. O orcamento de texturas estava cheio (383/384 MB, 600 despejos em 10 s) mas
  nenhuma textura foi recusada nem falhou. Checkpoint Cav100_CamCUF04 (~1022 s) fica ~50 s antes do video.
- A275 (`86de9bef`) -> A275b (`9476d25f`, out/builds/A275b_mem_9476d25f.nro, INSTALADA; hash do tradutor igual,
  0x18da39f9f9fa9080, caches valem):
  - anel de upload 64 -> 40 MB por slot (+16 de folga), cache de vertices 320 -> 256 MB: ~112 MB de heap de volta;
    teto de uma textura no anel fica 16 MB (com 1/4 de 40 cairia para 10 MB).
  - lazy_mem_report_regions (watchdog, a cada 30 s): por reserva, MB mapeados, +desde o ultimo, MB zerados.
  - [VIDEO] por video (draws do programa de video depois de 3 s sem): linha com heap/texturas e um frame traçado
    ~3 s depois, so no log (os 3 primeiros da sessao; sdmc:/switch/gow3/dk_video_trace_off desliga). A275 gravava
    alvos e texturas em rtdump/: 35 alvos, travou 5,9 s no video de abertura; A275b: ~190 ms.
  - Teste autonomo (colheita Oly100_CamLB30R, 60-90 s): imagem normal, 25-30 fps, anel no maximo 7,6 de 40 MB, 0
    envios omitidos. Memoria do jogo carregando o Olimpo num processo novo: r2 (arena do motor 1090 + regiao proxima
    896) 486 MB, 56 zerados; r3 (pool da GPU/Video Arena 1938) 770 MB, 0 zerados; r4 (onion 128) 8 MB: ~1270 MB,
    contra 1582 MB na sessao de 24 min => ~310 MB de historico (paginas tocadas antes e nao mais usadas). Zerado so
    56 MB: devolver chunks zerados rende pouco; o ganho real e a etapa 3 (liberacoes da Video Arena / arena).
- A276 (passo 3 da memoria, 2026-12-06) -> A276c `ccb31b41` (out/builds/A276c_pool_ccb31b41.nro, INSTALADA; so NRO,
  caches valem). No EBOOT: o motor divide a Video Arena (heap principal, alocador de bitmap f_0x18ecf0/f_0x18e140,
  2 bits por KB; 1784 MB em 0x..82dffc00 com o patch) e entrega quase tudo (maior livre - 256 MB = 1192 MB) a um
  POOL DE NIVEL (f_0x1ea380 -> f_0x1c9ec0: base u64 IMG+0x14f7228, usado u32 IMG+0x14f7230, tamanho u32
  IMG+0x14f7234). f_0x1c8a90 aloca subindo o topo; f_0x1c9060 (de f_0x1c99b0, no quadro f_0x1ea670, depois de um
  label de GPU) compacta copiando com a CPU e baixa o topo. Heaps de CPU: f_0x18e990 (boundary tags, lista circular
  pelo cabecalho), "principal" IMG+0x4762f8 (511 MB) e "Levels" IMG+0x46fe98 (512 MB), na arena de 1088 MB.
  - switch/source/pool_trim.c + 2 ganchos (scripts/game_hooks.py): a cada 60 quadros, no quadro do motor logo depois
    de f_0x1c99b0, devolve ao heap (lazy_mem_give_back: svcUnmap* + free) os chunks acima do topo atual E do topo de
    60 quadros antes, ate 32 por passada (0,3 ms). Para sozinha se outra thread alocar no pool (0 vezes) ou se algo
    tocar um chunk devolvido acima do topo VIVO. sdmc:/switch/gow3/devolver_off ou live_cmd "devolver 0" desligam.
  - Relatorio a cada 30 s: topo/tamanho/mapeado acima, alocacoes, chunks que voltaram; livre-e-mapeado nos heaps
    de CPU e na Video Arena fora do pool (leitura validada, sem lock).
  - 3997c6bb caiu no inicio (o autoteste do lazy_mem cria a propria regiao, sem os arrays novos: corrigido em
    17a46496). 17a46496 marcou 3 chunks "acima do topo" (memcpy do jogo f_0x2e2e80): era alocacao legitima comparada
    com o topo de 60 quadros antes; ccb31b41 compara com o topo vivo.
  - Carga nova do Olimpo: topo 623 de 1192 MB, so 10 MB acima dele (devolvidos); principal 0 MB, Levels 8 MB, Video
    Arena fora do pool 0 MB livres e mapeados. O ganho fica para as transicoes de fase (sessao longa do usuario).
- Sessao do usuario com A276c (2026-12-06, checkpoint Cav100_CamCUF04): o FLAMEINT apareceu NORMAL (video 2, trace
  do frame 3228 com 22 draws: referencia de quadro bom; a tela branca nao se repete numa carga nova). Depois, ao
  carregar OLY230, CRASH: memcpy do jogo (f_0x2e2e80, chamado de 0x2425a4/0x241bf1) escrevendo no pool de nivel
  (0x..efc00000, inicio de chunk, acima do ultimo topo visto: alocacao nova do OLY230) e o lazy_mem NAO conseguiu
  mapear o chunk (commit falso; o build nao dizia por que). Devolucao naquela sessao: 978 MB em 20 passadas, 574 MB
  voltaram (rotatividade alta: espera de 2 s). Suspeitas: heap sem bloco contiguo de 2 MB (fragmentado pela
  rotatividade) ou o kernel recusando o mapeamento.
  - Console: sdmc:/switch/gow3/devolver_off criado (devolucao DESLIGADA, como antes do A276).
  - A276d `6253806f` (out/builds/A276d_diag_6253806f.nro, INSTALADA): commit guarda motivo/rc da falha e o
    crash.txt mostra "[CRASH] memoria sob demanda: N falhas ao mapear, a ultima ... (motivo, rc)"; o relatorio de
    30 s conta os blocos de memoria do processo (svcQueryMemory); quarentena de 30 s (15 passadas) antes de
    devolver. Carga nova do Olimpo sem devolucao: 2228 blocos (heap 1482, codigo de modulo 638) para ~630 chunks
    mapeados: ~3,5 blocos por chunk (o kernel nao junta mapeamentos separados).
- Sessao do usuario com A276d (2026-12-06, ~20 min de CUF04 a Oly350/Oly200, devolucao desligada): SEM crash. Lentos:
  (1) ~691-711 s, Oly275 (entrada da cidade): 15-17 fps, GPU: passada principal 29,8 ms com 1008 draws, 943 draws
  com luzes por objeto e 973 mil vertices/quadro no laco de luzes (normal: ~220 draws, ~250 mil); (2) fim, 1112-1222 s,
  Oly350/Oly200 (civis, grunts, ciclopes): 17-24 fps, CPU: [ETAPAS] 43-55 ms/quadro, main rodando 30-40 ms (normal 15),
  pronto sem host 11-13, nucleos 95/75/83/40%; GPU 27-37 ms; a thread da GPU espera o jogo 21-23 ms. f_0x214ef0
  (processamento por objeto chamado de f_0x2dd6b0 <- job f_0x1fb620; usa f_0x1fb0d0/1fb350/1fb4b0, contadores por
  objeto de 0x160 bytes) vai de 1,4% para 3,4% (main) e 3,1% (worker0): 9,2% de todas as amostras. Sem compilacao
  (fila 0), orcamento de texturas sem recusas, heap ~300 MB. Memoria no fim: pool topo 510 de 1192 MB com 336 MB
  mapeados acima (o que a devolucao recuperaria), blocos do kernel 2810. Progresso do usuario ficou em
  colheita_lixo (modo checkpoint); ultimo checkpoint Oly350_CamWRT10.
- A277 (2026-12-06), CPU: perfil da sessao acima nas threads do jogo: 12,9% nas linhas de chamada (gravar/recarregar
  registradores no X64Ctx) + 4,8% nos auxiliares vetoriais do contexto = ~18% so de sincronia (f_0x214ef0: 11,7% dela
  so na sincronia, quase toda nas chamadas a f_0x1fb0d0, teste de frustum de ~40 instrucoes que le rdi, rsp e xmm0 e
  custava ~70 acessos ao contexto por chamada). scripts/live_calls.py (depois do abi_calls.py; todos os game_NNN.c de
  uma vez; recusa arquivos ja processados): vivacidade dos locais (R_*, F_*, V*) por funcao promovida e, por ponto
  fixo no grafo de chamadas, o que cada funcao le na entrada (conjunto de leitura) e o que pode deixar escrito no
  contexto (conjunto de escrita; tudo se houver x64_dispatch/x64_unimpl/chamada a funcao nao promovida). Antes da
  chamada: grava o que o chamado le ou o que segue vivo e ele pode escrever; depois: recarrega o que segue vivo e ele
  pode escrever; prologo: local nao lido antes de escrito comeca em 0. 45 funcoes opacas (43 leem ctx->vec direto,
  2 ganchos que leem o contexto: gow3_tiles, gow3_pool_alloc_seen). Backup: out/backup/game_antes_A277.tar.zst.
  - A277 `37c51748` CAIU NO INICIO (far=0x3 em f_0x23f350 0x23f5e1: [rbp-0x48] = rdi de entrada = 3). Causa: o
    promote_regs so grava antes de uma chamada o que a propria funcao escreve; o resto passa ADIANTE pelo contexto
    (f_0x23f630 nao mexe em rdi e o entrega a f_0x23f350 por chamada de cauda). O conjunto de leitura nao contava
    essas leituras de passagem, e o chamador de f_0x23f630 deixou de gravar rdi.
  - A277b `e3bd7740`: leitura de passagem = (leitura do chamado) - (o que a linha da chamada grava), em toda linha
    com X64_CALL_DIRECT/x64_dispatch/x64_unimpl (chamadas comuns, de cauda, condicionais). 28186 chamadas
    reescritas: -26120 gravacoes, -19313 vetoriais, -157919 recargas (muitas o GCC ja descartava), -38914
    vetoriais, -28079 cargas de prologo. f_0x1fb0d0: le rsp/rdi/xmm0, escreve rax/rdx/rsp/xmm0-1; a chamada em
    f_0x214ef0 grava rax/rdi/rsp/V0/V1 e recarrega rax/rsp/V1 (era tudo). O que sobra por chamada e o custo do
    ABI do ARM (o GCC salva na pilha os locais vivos em registradores nao preservados).
- A277c `3de18a7c` (plano A, GPU; gow3_lightcull.h + gow3_render_dk.cpp, hash do tradutor inalterado): nas cenas
  pesadas a sessao acima tinha 19-22 luzes por draw -> 9-11 apos o corte, 732-881 mil vertices/quadro e 78-168 draws
  com esqueleto por quadro (o corte por caixa nao vale para eles). Gow3LightCull::FastLoops reescreve os 5 lacos de
  um VS aceito pelo CheckShader: (1) luz fora do alcance (t = w * distancia >= 1: fator (1 + cos(pi))^2 / 4 = 0)
  pula direto para a proxima, antes de N.L, normalizacao, cos e produtos (no 1o laco a definicao de t sobe para
  antes do N.L); (2) cos(2 pi * fract(x / 2 pi)) (v_cos do GCN, em voltas) vira cos(x), x em [0, pi]. Testado no PC
  (tools/lightcull_fast_check.cpp) com os 15 VS com luzes de out/aot_inputs: todos transformados, compilam no UAM
  (codigo 64-128 bytes menor; o ganho e dinamico). No console: o trabalho de verificacao das luzes (que ja
  retraduz o programa) gera o VS rapido; se o hash do GLSL verificado = modulo VS do programa, a thread de
  compilacao o compila quando a fila do UAM esta vazia (o .dksh fica no SD para as proximas sessoes) e o draw
  passa a usar o VS rapido. live_cmd "luzrapida 0|1"; sdmc:/switch/gow3/dk_sem_luzrapida nem gera. Linha a cada
  300 quadros: "luzes rapidas (luzrapida N): X programas com o VS rapido, Y na fila, ...".
- A277c no console (2026-12-07, tools/bench_ponto.py --ab luzrapida): 116 programas ganharam o VS rapido (0 recusados,
  0 falharam; ~1-2 s cada na thread de compilacao, depois do SD), imagem normal. O A/B NAO valeu: "luzrapida" faltava
  na lista de comandos repassados ao renderer em gpu_gl.c (ficou ligado a sessao toda). A sessao tambem carregou
  outro lugar (salao, 22,6 fps, GPU 31 ms) em vez do bau da A277b: o jogo grava checkpoint durante a sessao e
  runtime_savedata.c copia para a pasta colheita/<WAD>_<cam> do proprio checkpoint ("[COLHEITA] save ... ->"), entao
  comparar builds entre sessoes so no mesmo lugar (conferir as capturas); A/B dentro da sessao e o confiavel.
- Perfil das threads do jogo na A277b (tools/perfil_sincronia.py <perfil> <elf> [janelas]; FONTES=<dir> para outra
  build): sincronia nas chamadas 13,6% (era 13,6% na A276d: o que sobra e o custo do AArch64 em cada chamada) +
  vetores do contexto 4,4% (era 5,9%). Por instrucao A64 (objdump so dos PCs amostrados): ldr x/w 21,8%, ldr q 9%,
  ins 6,2%, str/stp ~12%; acessos pela pilha (spills) so ~5%: o codigo e limitado por memoria do jogo.
- A278 (CPU): scripts/shuffles.py, passo novo sobre as fontes do jogo (qualquer ordem com os outros): shufps/pshufd/
  unpck*ps/movlhps/movhlps/punpck*qdq eram escritos pista a pista (r = {0}; r[0] = a[2]; ...) e o GCC os mantinha
  literalmente: movi + um ins por pista (cadeia de ~15 ciclos no A57). Agora __builtin_shuffle(a, b, mascara): dup
  para difusao, zip1/zip2 para unpack, tbl de constante nos outros. 23454 blocos em 35 arquivos (47 formas distintas,
  todas conferidas bit a bit contra a original em 2000 entradas aleatorias, -O2 e -O0). Tambem gpu_gl.c: "luzrapida"
  repassado ao renderer e todo comando desse grupo vai para o gow3.log como "[CMD] ..." (bench_comparar.py --por).
  Backup das fontes antes: out/backup/game_antes_A278.tar.zst. Ordem dos passos (falta o script dump->NRO):
  ... abi_calls -> live_calls -> shuffles (-> spin_local, a seguir).
- A278 `28647cf7` (shuffles + luzrapida repassado) no console, salao do Oly350 (mesmo checkpoint, camera de outro
  lado que a da A277c: nao comparavel entre si). A/B de luzrapida na mesma sessao: 0 = 21,20 fps GPU 41,3 ms,
  1 = 21,19 fps GPU 41,8 ms: o VS rapido nao muda nada nessa cena (fica ligado, inofensivo; 154 programas). Perfil por
  instrucao na mesma sala (A277c x A278): ins 6,6% -> 1,3% das amostras do jogo, permutas 0,3% -> 2,0%, pilha +1,5%.
- A278b `87b00fce`: scripts/spin_local.py: os pontos de spin (4840 em 1885 funcoes) contam num local
  (uint32_t spin_n = 0x1000; if (--spin_n == 0) { spin_n = 0x1000; ...yield... }) em vez de ++ctx->spin_counter:
  o fim de laco vira subs + b.eq, sem ler/gravar o contexto. Backup antes: out/backup/game_antes_A278b.tar.zst.
- A279 `adfa178b`: scripts/inline_leaves.py (ultimo passo): folhas promovidas sem chamada de nenhum tipo, sem ponto
  de spin e com <= 60 instrucoes x86 (1947; 695 chamadas diretamente em 4547 lugares) ganham uma copia static inline
  always_inline (fi_0x...) em cada arquivo que as chama; X64_CALL_DIRECT(ctx, rva, f_x) -> fi_x(ctx) (sem rip,
  rva_hist e tick de preempcao: folha sem laco). Mesmo texto do corpo: o GCC encaminha as gravacoes do contexto da
  linha da chamada para as leituras do prologo (f_0x1fb0d0 dentro da f_0x214ef0 roda em registradores; sobram as
  gravacoes no contexto). .text 29,31 MB (A277b) -> 29,09 (A278) -> 28,89 MB (A279). Backup antes:
  out/backup/game_antes_A279.tar.zst. Ordem: ... abi_calls -> live_calls -> shuffles -> spin_local -> inline_leaves.
  Console (salao, mesma camera da A278 na captura): 23,5 fps x 21,2 (quadro 42,4 x 47,2 ms), workers 29,5 x 33,9 ms
  de CPU por quadro; "pronto sem host" 1,6 x 10,3 ms. Sem crash.
- Repeticao (2026-12-07, mesma camera nas capturas): A278 20,7 / 21,2 fps (quadro 48,1 / 47,2 ms, pronto sem host
  10,5), A279 23,5 / 23,8 fps (quadro 42,4 / 43,0 ms, pronto sem host 1,7), GPU 39-41 ms nas duas. +12%, sem crash
  em ~10 min. Uma abertura caiu no erro aleatorio de posicionamento de memoria do sistema (tela "[ERRO] O sistema
  posicionou a memoria...": nao e da build; abrir de novo resolve). A279 adfa178b fica instalada.
  Perfil da A279 (threads do jogo): sincronia nas chamadas 12,2% + vetores do contexto 4,6%; x64_dispatch +
  x64_dispatch_slow ~3,3% de todas as amostras (cache de 8192 ponteiros para entradas da tabela: duas leituras
  dependentes por chamada indireta). Proximos: cache do dispatch com {rva, func} na propria entrada (ou cache por
  lugar de chamada), movmskps (14 instrucoes por 4 extracoes de pista; o addv do A57 e lento, medir antes).
- Crash da A279 na abertura (usuario, 2026-12-07, 1 em ~4 aberturas): brbDriver em f_0x266a40 (0x266afc), leitura em
  0xa8: o contador em IMG+0x1b0e32c dizia que havia itens e o ponteiro da lista em IMG+0x1b0e330 estava nulo. No log, a
  brbDriver so comecou ~10 s depois de criada (nas aberturas boas comeca na hora), e a main ficou esse tempo no laco
  de espera dela (0x27b6ec, usleep 10000, f_0x244600 -> f_0x24e1f0). Causa: a IntroLoaderThread espera o contador de
  flips em 0x185510 com um laco cuja unica chamada e a folha f_0x1a1500. Esse laco nao tem ponto de spin (a chamada
  e que cedia: tick de preempcao a cada chamada, hle_thread_preempt a cada 4096). Com o inline da A279 o laco nunca
  cede, e a brbDriver fixa no host 2 (o mesmo do laco) nao entra. Correcao A279b: X64_LEAF_TICK (x64ctx.h) em cada
  lugar inline, no inicio do comando que grava o contexto para a chamada (o GCC continua encaminhando as gravacoes
  para a copia). scripts/inline_leaves.py refeito sobre out/backup/game_antes_A279.tar.zst (fontes da A279 sem o tick:
  out/backup/game_A279_sem_tick.tar.zst). Licao: um passo que tira uma chamada tem que manter o tick dela.
- A279b `14f79986` (A279 + X64_LEAF_TICK nos 4547 lugares inline; NRO +370 KB pelo caminho frio do tick) no console:
  5 aberturas seguidas sem crash, a brbDriver comecando na linha 108 do log em todas (antes das snd_stream, como na
  A278; na abertura que crashou ela so veio na 904, depois dos WADs). Bench no salao, camera quase igual (Kratos um
  pouco mais perto na A279b): A279 22,6 fps x A279b 21,9 fps, quadro 45,5 ms nas duas, main rodando 41,2 x 41,3 ms,
  GPU 42,0 x 42,9 ms (a GPU limita nessa vista): o tick nao aparece na medida. Duas sessoes da A279b cairam no balcao
  do altar de save (28-29 fps, GPU 22-25 ms), nao comparaveis. A279b fica instalada.
- Sessao do usuario na A279b (2026-12-07, out/capturas/2026-12-07_5fps, save proprio: OLY275 -> OLY300, perseguicao ao
  Hermes com civis em panico). t=341-361 s: 15-16 fps de media (dips de ~5 fps, pior quadro 367 ms). Draws por quadro
  de ~1000 para 2000-3200; GPU 48-95 ms por quadro (passada principal 1139 draws, 37,6 ms); thread de GPU gravando
  38-59 ms por quadro (vertices 20 ms, programa 12 ms; BindVertexInputs 15,8, ProgramSpec 9,6, RefreshFlatBuf 8,6);
  main rodando 28-32 ms e bloqueada 18-23 ms esperando o envio. Nao e o codigo do jogo na CPU: renderer (gravacao por
  draw ~20 us) e GPU. Junto, ~150 programas novos na regiao: verificacao das luzes por objeto 0,2-1,5 s cada (refeita a
  cada sessao: lc_state so vem da verificacao) e o VS rapido de cada um para o UAM (traducao 30-53%, compilacao 12-34%
  de um nucleo; n3 85% contra 41%).
  Morte em t~362 s e tela branca dai em diante (80 s, 30 fps, 1470 draws, passadas normais). O readback da exposicao
  (0x12ee02c00, RG16F) estava 7,91/0,0283 desde t~221 s e ficou 0/0 depois da morte. 0/0 tambem aparece em cargas de
  nivel (t~190 s, voltou) e por minutos na sessao 2026-12-06_cutscene: sozinho nao prova a causa. Falta reproduzir e
  capturar o quadro branco (debug_combos + L+R+ZL+ZR).
- Tela branca depois de "voltar ao ultimo checkpoint" (captura do usuario, out/capturas/2026-12-07_branco, frame 10145;
  frame normal de comparacao no salao: out/capturas/2026-12-07_normal, frame 14515). A cadeia de exposicao
  (HDRLuminance.fx, progs 6-10: luma x8 da cena -> 960x540 -> 320x270 -> 40x45 -> 8x9 -> 1x1, alternando maximo e
  media; o 1x1 RG16F volta para a CPU do jogo) tinha saida zero no frame branco, com o alvo 9 (entrada, a cena em
  sRGB) normal no fim do frame (RGB medio ~16, igual ao frame normal, onde a saida do prog 6 tem media 0,05 e o
  readback 0,73/0,051). Motivo: os 5 draws do HDR sairam com 2 vertices (prim 4 n2, stride 28); no bench e no frame
  normal sao 3 vertices com stride 20. Decompilado: f_0x1642d0 liga os slots de vertice 0 (3 floats) e 2 (2
  floats) do contexto (IMG+0x14b78c0, formato do slot em +0x434+16*s) e cada passe (f_0x164520) troca de tecnica com
  mascara 0xffffff9f, que pula o bit 0x40 de f_0x1aae70 (limpar o formato dos 16 slots). O draw de vertices inline
  f_0x1a4b50 soma todo slot ligado no stride e conta bytes/stride. No frame normal, antes do HDR vem a composicao da
  chuva em meia resolucao (progs 59 e 45, mascara cheia: slots limpos); no frame branco a chuva vai direto no alvo
  da cena e o ultimo draw e uma malha (prog 158) que deixou o slot 1 com 8 bytes: stride 12+8+8 = 28, UV em +20,
  0x3c/28 = 2 vertices, nada desenhado. O 1x1 fica com o ultimo valor (os readbacks congelados por minutos: 8/0,05 desde
  t~230 s nesta sessao, 7,91/0,0283 desde t~221 s na anterior; outras sessoes tambem tem trechos iguais) e, zerado
  depois do checkpoint, a exposicao vai ao infinito: branco. Correcao A280 (scripts/game_hooks.py, hook em
  L_0x1642d0): os 16 slots limpos na entrada de f_0x1642d0, como o bit 0x40 faz; live_cmd "hdrslots 0|1".
  A280 `f72814ca` (A279b + esse hook; gow3_hdr_slots em x64ctx.c registra no log, como "[HDR] slots de vertice
  herdados", os slots alem do 0 e do 2 que encontra ligados) instalada e aberta no console (save do usuario, salao,
  out/capturas/2026-12-07_a280): 30 fps, imagem normal, sem crash. O slot 1 herdado (0x0002) aparece na tela de
  titulo e numa rajada de 16-31 chamadas na carga do nivel; no salao, depois, a composicao da chuva limpa os slots.
  O readback de exposicao varia a cada quadro (0,66-1,41 / 0,038-0,058). Falta o teste do usuario na perseguicao ao
  Hermes (chuva direto na cena: o slot herdado em todo quadro), com morte e "voltar ao ultimo checkpoint".

## 2026-12-07/08 — Olimpia: decodificacao ATRAC9 mais leve no nucleo 1 (A288/A289)

- Contexto (save 4/16 "Cidade de Olimpia", luta continua, scratchpad cidade.py): o quadro de A287 (~37 ms) era main
  rodando ~24, bloqueada ~8 (espera do rotulo de fim de quadro em f_0x1f07d0), pronta sem host ~5. O rotulo e escrito
  quando a THREAD DE GPU processa o EOP (hle_gnm.c), entao a main espera a thread de GPU. O nucleo 1 (thread de GPU 0x2B
  + fila do libSceAjm a 0x2A acima dela, A266) estava em 87-97%.
- A288 (`2ebf2402`): o perfilador amostra a fila do Ajm como "thread_ajm" (so enquanto decodifica); a linha
  "[AUDIO] ajm" ganhou quadros ATRAC9/s e quadros x canais/s. Na cidade: todo job e mono, ~15 mil quadros/s (~75 vozes
  a 48 kHz), 16,5 us por quadro = ~244 ms/s no nucleo 1. Perfil: RunImdctF32 34%, UnpackFrame 25% (a cadeia do Huffman
  relia MaxBitSize, Buffer, Lookup e Bits a cada valor e gravava a posicao: -fno-strict-aliasing), copia amostra a
  amostra do at9_frame 7%, DequantizeSpectra 6,6%, memset 3,8%, ScaleSpectrumBlock 3,8%. As instrucoes mais quentes
  sao leituras de estado frio (o overlap de cada voz, as tabelas do Huffman).
- A289 (`6a2d5052`, instalada), tudo com o PCM identico bit a bit: overlap da IMDCT em float (ImdctPreviousF: os
  valores ja eram produtos de floats) e o laco final, a entrada da Dct4 e a dequantizacao/escala em NEON; o
  embaralhamento final por tabela de indices; ReadSpectra com o leitor e o codebook em locais e os valores
  desempacotados na hora; sem memset de QuantizedSpectra (toda unidade codificada e escrita: conferido para os 312
  codebooks) e so ate o fim das unidades codificadas em Spectra/QuantizedSpectraFine; at9_frame copia o PCM direto
  para S16 intercalado/mono. tools/at9_bench.c (qualquer .at9 RIFF; com o sce_sys/snd0.at9 do dump: hash do PCM
  2383324d9b0b0cf8 antes e depois, x86 e ARM via qemu com as flags do Switch; caminho mono testado a parte, 6000
  quadros iguais). Console: 13,3 us por quadro (-19,5%), ~199 ms/s contra ~244 na mesma carga. Backup do original:
  out/backup/libatrac9_antes_A289.tar.
- A289b (`0af88720`): PCM de 16 bits direto do laco final da IMDCT (sem o Pcm em double): 13,28 us, sem ganho;
  desfeito.
- FPS (mesmo save, lutas diferentes, entao indicativo): A281b 24,0 / A287 26,9 / A289 28,4 fps; quadros acima de
  50 ms por 10 s: 36 / 13,5 / 5,0. O gow3_nx.ini do console tem limite de 30 fps (intervalo de troca 2) em todas as
  rodadas. A/B na mesma sessao "fpscap 30 | fpscap 60": 26,23 / 26,32 fps -> nas lutas pesadas o limite nao segura
  nada. Nelas a thread de GPU passa 84% em gow3_dk_draw e espera so 2%: ELA e o gargalo (nucleo 1), nao a main
  (que fica ~8 ms bloqueada por quadro esperando por ela). Nas partes leves a thread de GPU espera ~14% em
  Swapchain::acquireImage (o limite de 30 segurando).
- Main (pilhas A288/A289): plana. f_0x1b9240 34% inclusivo (f_0x1c3470 23%), f_0x1e8960 27% (f_0x153740 14%),
  f_0x1c5920 19,5%; no codigo do jogo 35% sao acessos a memoria do jogo, despacho indireto ~2% (o load do cache de
  despacho de 64 KB e o salto indireto). Nenhuma passada do recompilador rende muito ali agora.
- Proximo: custo por draw da thread de GPU (BindStageTextures 15%, GetProgram 14% [ProgramSpec 12,8%],
  BindVertexInputs 13%, BindStageBuffers 11,5%); dividir os lotes do Ajm com um ajudante no nucleo 3 (cada job e uma
  voz independente) tiraria ate metade dos ~200 ms/s restantes do nucleo 1.

## 2026-12-08 — Olimpia: thread de GPU (A290-A295)

Medida: `us/draw` = soma das fases de draw do [GPU TEMPO] / draws, nas janelas com 600+ draws por frame, separada
pelos lados do A/B na mesma sessao (cidade.py carregar 4, a luta da Cidade de Olimpia, limite de 30 fps). Entre
sessoes a luta muda (1000 a 1750 draws por frame) e o custo por draw sobe com o numero de draws: so o A/B na mesma
sessao compara.

- A fila do libSceAjm (a decodificacao ATRAC9, ~200-250 ms/s nas lutas) a 0x2A no nucleo 1 preempta a thread de GPU,
  o gargalo ali. A/B "ajmq 1 0x2A | ajmq <n> <prio>":
  - nucleo 3 a 0x2A (A290): 28,63 / 29,03 fps, draws 21,5 / 19,4 ms por frame; mas falhas de audio 11 / 4 e, numa
    segunda sessao, 15 e 46 no nucleo 3, e uma thread sustentada nossa acima das do sistema no nucleo 3 ja travou o
    menu HOME (A186/A187). Nao fica.
  - nucleo 3 a 0x3B (abaixo do sistema, como as compilacoes): 1733 falhas de audio, a decodificacao sufocada (maior
    lote 1,4 s). Inviavel.
  - nucleo 0 a 0x2A (A295, padrao): 25,88 / 27,22 fps (+5%), 17,38 / 16,00 us por draw, falhas 0 / 5 em 170 s, o
    mesmo custo de decodificacao (207 ms/s) — o thread principal do jogo, no nucleo 0, tem folga esperando a thread
    de GPU. Camara da Chama (leve, no limite): 29,76 / 29,99, 0 / 0 falhas. sdmc:/switch/gow3/ajm_nucleo1 volta ao
    nucleo 1; ajm_nucleo3 poe no nucleo 3 a 0x3B.
  - Verificacao do A295 na cidade (outra sessao): decodificacao no nucleo 0, 2 falhas de audio em 340 s, ~15,3 us
    por draw com ~1700 draws por frame (A293 com o nucleo 1: 17,4-18,0).
- A291: Gow3Common::SampleSum/DenseSum com prefetch adiante (FastSampleSum/FastDenseSum no gow3_render_dk.cpp, os
  mesmos valores: 12104 casos x86 e ARM). live_cmd "sumpf 0|1". Duas sessoes A/B: texturas 3,28 -> 3,23 us por
  draw e 15,39 -> 15,23 us por draw no total (~1%); FPS dentro do ruido. Fica ligado.
- A292: front direto para o SamplerFor (o unordered_map dos samplers, ~1,2% da thread), GetTarget e as releituras dos
  alvos do draw pelo TargetLookup (~1%), o insert do conjunto de HTILEs so para um HTILE diferente do ultimo (~0,6%).
- A294: a estatistica "pulados pela GPU" da oclusao (duas leituras de memoria nao cacheada por draw condicionado,
  ~0,7%) so 1 frame em 8; a media por frame continua certa (206 pulados por frame na verificacao).
- Perfil da thread de GPU (A293, cidade): gow3_dk_draw 78% inclusivo; GetProgram 13,4% (ProgramSpec 12% = proprio
  4,4% + SrtWalkerRun 4,2% + VertexAttribute::GetSharp 1,7%), BindStageTextures 13,1% (GuestTextureDescriptor 5,5%:
  TextureDense 2,7%), BindVertexInputs 12,6% (CachedRangeFor 3,2%, UploadShared 2,1%), BindStageBuffers 11,1%
  (UploadShared 4,5%), LightCullApply 3,8%. Quase tudo e falta de cache: leituras da memoria do jogo (descritores,
  V#s, constantes escritas por outro nucleo) e das tabelas diretas (front de faixas 1,5 MB, memos).
- A296 (ec59b432, nao instalado; so muda o hash): o hash do tradutor (translator_hash.cmake) le de gpu/shim so
  common/ e core/, os shims que o Switch usa. Os cabecalhos do port de PC ali (imgui, tracy, sdl_window...) nao estao
  no repositorio OlympusPort, e um build a partir dele dava outro hash que a pasta completa. Novo hash
  0xa0dd0c9fb73dd4c5: os caches de shader anteriores sao refeitos uma vez ([Y] ou AOT).
- gerar.sh + scripts/pacote.py: da dump ao pacote do SD num comando, num conteiner (tools/container/Containerfile:
  devkitA64 + meson/bison/flex/mako + iced-x86). Etapas imagem, codigo, uam, gpulib, nro, pacote; --de/--ate.
  A regeneracao do zero agora reproduz o codigo testado: o PLT0 (0x2e9c80) entra sempre no recompile_all (antes so
  vinha da tabela anterior, e a falta dele deslocava a divisao de game_030..034), a vida infinita (A199, aplicada a mao)
  virou gancho do game_hooks.py, e a ordem das passadas e a da historia: direct_calls, game_hooks, frame_stages,
  abi_calls, live_calls, shuffles, spin_local, inline_leaves, pshufb_tbl (ganchos que leem o ctx antes do live_calls,
  senao quem chama nao sincroniza o que eles leem; frame_stages antes do inline_leaves). Resultado: .text do NRO
  identico ao A296; codigo igual em Python 3.11 (conteiner) e 3.14 (host). scripts/referencia.json guarda os hashes
  da dump testada, do boot-linked.bin e do codigo gerado; o gerar.sh avisa quando diferem. ~3 min com o build ja feito.

## 2026-12-08 — rosto do Kratos no menu (relato do usuario: "ao iniciar um novo jogo o rosto fica bugado")

- Reproduzido no console (sys-botbase, rajadas de 96-144 prints em ~35 s na tela de dificuldade; scripts e folhas em
  out/capturas/2026-12-08_kratos: bissec.py instala um NRO com md5 e abre ate a dificuldade, rajada.py manda live_cmd e
  tira a rajada, folha.sh recorta os rostos). Em quadros soltos (~2-5 de 144) partes do rosto ficam brancas com bordas
  de poligono (brilhos em triangulos soltos), quase sempre do lado da tatuagem, quando a cabeca gira para a camera; num
  quadro a metade inteira da tatuagem saiu branca com contorno escuro.
- NAO veio das atualizacoes recentes: igual no A260 (01/12), A279b (antes do gancho hdrslots do A280) e A295. Nao muda
  com: hdrslots 0, specmask 0, lightcull 0, throttle 1, dof 0, fpscap 30, dk_no_aot (cache AOT fora), nem com tudo junto
  (tstable 1, vcache 0, vskip 0, vstable 1, ubodedup 0, sumpf 0, luzrapida 0, specmask 0, varcheck 1, twin 0).
  gow3_nx.ini do usuario: DoF e bloom ligados, fps_cap 0 (menu a 60).
- Bissecao segura: do A252b ao A295 o hash do tradutor e o mesmo (0x18da39f9f9fa9080; hashscan.py acha o movz/movk da
  constante no NRO: A296 da 0xa0dd0c9fb73dd4c5, A252 nenhum dos dois); o A279b leu o cache AOT (81222 programas) e o
  tcache_r2 e novo a cada sessao (dk_tcache_fresh). dk_no_aot ficou "0" no SD.
- Proximo: capture N com trace num lote que pegue o quadro (os dumps so por MTP) e comparar o draw do rosto com um
  quadro bom: programa, texturas, V#/constantes. Ainda sem bissecao antes do A252b (outro hash: menu sem AOT).

## 2026-12-08 — A297: brilho, orbes do menu de upgrade e lente de Hera (portados do GOW3rehooked, GPL-2.0-or-later)

- Brilho (GOW3rehooked 49b77cf): a opcao Exibicao > Brilho chama sceVideoOutAdjustColor (HLE 214) com o gamma, que era
  ignorado. Agora vai para gow3_dk_set_gamma, e a apresentacao, com gamma != 1, troca o blit por um triangulo de tela
  cheia (PresentWithGamma em gow3_render_dk.cpp: pow(cor, gamma) num UBO, view UNORM do alvo, 2 descritores proprios
  por slot; estado reposto depois como no inicio do quadro). sceVideoOutColorSettingsSetGamma (HLE 213) guarda o
  gamma nas configuracoes. live_cmd "gamma F" e "presentshader 0|1" (forca o passe com gamma 1). Primeiro build saiu
  de cabeca para baixo (o clip space do deko3d tem y para cima): corrigido no A297b.
  Console: com gamma 1 o passe e o blit dao a mesma imagem (luminancia media 21,41 x 21,43); o slider do jogo vai de
  0,94 a 1,10 em passos de 0,02 (padrao 1,02 no save do usuario), monotonico, rampa cinza da tela de calibracao
  medida a cada passo (primeira celula 16 -> 13 com 4 cliques a esquerda, 16 -> 20 com 4 a direita). 60 FPS no menu.
- Orbes (4426c2e): o menu Fortalecer (PandoraMenu do R_UI.WAD) despeja orbes no estado DumpOrbs a cada evento 0x64,
  que o jogo manda uma vez por quadro. Gancho em 0x15598d (BroadcastScriptEvent -> f_0x154150) chama
  gow3_powerup_dispatch (x64ctx.c), que repete o despacho pelo relogio enquanto esse script despeja (mesmas checagens
  do GOW3rehooked: tipo 0x138, topo da pilha 0x4e4, bytecode do handler no blob). A transferencia acelera a cada tique:
  segurando 1,5 s na Cabeca de Helios (2500) o original passou ~560 orbes, 120/s (o valor do GOW3rehooked) completou o
  item inteiro, 60/s ~ o original (2265 x 2336 faltando aos 1,08 s). Padrao 60, o do PS4 a 60 FPS: igual ao jogo no
  menu a 60 e estavel se o menu cair. live_cmd "orbs 0|60|120". Saves do console com backup e conferidos por md5 antes
  e depois (nada foi salvo).
- Lente do jardim de Hera (d968dd5): f_0x196b50 dimensiona as copias de tela com trunc(tamanho * extensao * rcpps), que
  cai logo abaixo do inteiro (1023,9999): a ultima linha nao era copiada e a refracao amostrava preto. Os dois cvttss2si
  (0x196caf, 0x196d22) viram arredondamento (ganchos do game_hooks.py). Sem teste visual: nenhum save no jardim.
- StepFrame/camera POS400 (45eeda3) fica para depois: depende de como o "Frame step" do game_patches e o A269 tratam
  o passo do quadro.
- scripts/referencia.json regravado (codigo bb935c3a...). Builds: out/builds/A297c_brilho_orbes60_hera_20a847fa (o
  hash do tradutor e o do A296, 0xa0dd0c9fb73dd4c5: o cache AOT antigo e ignorado uma vez e refeito).

## 2026-12-08 — rosto do Kratos (continuacao): as manchas do menu sao o relampago

- O usuario esclareceu: o defeito e no jogo, apos Novo Jogo, com o Kratos andando ("texturas borbulhando").
- No menu (tela de dificuldade, rajadas de 96 prints): manchas em ~5-8 de 96 quadros com defer 0/1, specmemo/tmemo/
  afront/drawfast/walker/occl 0, flipfirst 0: nada muda. Nenhuma textura carregada no menu (541 o tempo todo), entao
  nao e o placeholder branco do limite de cargas por quadro (MaxTextureLoadsPerFrame 32).
- A298 (8e73fb94, instalado): live_cmd "tracelog N [prog...]" rastreia N quadros so no log (sem dumps; ~1 quadro/s
  enquanto rastreia) e o rastro traz o hash de cada buffer do draw. Cabeca no menu: prepasse progs 13/14, cor 16/19/
  21/22/26; entre quadros so mudam os ossos (vs_b0 16 KB), vs_b1, o ps_b0 e o cubo de luz ambiente 8x8x6 do compute 1
  (buffer duplo, alterna). "ubodiag 21 400": o vs2 (96 bytes) do VS da cabeca tem uma luz nas palavras 16-23; em
  rajadas de ~8-20 quadros ela vira direcional (w19 = 0, direcao ~(0, 0.5, -0.87)) com cor subindo e descendo
  (9.6 -> 25 -> 66 -> 123 -> 110 -> 53 -> 21 -> 5, depois outra rampa): o relampago da tempestade. No print com a
  mancha o raio aparece no ceu no quadro anterior. Luz por vertice e saturada: regioes brancas com borda de poligono.
  Por isso nenhuma chave mudava a contagem.
- Em aberto: se no PS4 o relampago clareia o rosto do mesmo jeito (perguntado ao usuario), e o "borbulhar" no jogo
  (a abertura em Gaia tambem tem tempestade). Candidatos se nao for o relampago: amostragem espacada do cache de
  vertices (vstable/vgarlic) em malhas que voltam a mudar, placeholder branco pelo limite de cargas de textura.

## 2026-12-08 — A299: o "borbulhar" do Kratos era o EQUAL sem posicao exata (corrigido)

- Video do usuario (VID_20261208_152856): ao confirmar Novo Jogo, nos closes do rosto da abertura, a pele mostra
  remendos com borda de poligono. Rajada da transicao no A298: no close do olho a pele vira cacos serrilhados; com
  "eqslope 1000" (o declive antigo do vies do EQUAL) o mesmo close sai limpo.
- Causa: desde o log 200 os VS rodam sem "precise" (desempenho) e o UAM funde multiplica-soma de um jeito no VS da
  pre-passada de profundidade e de outro no da passada EQUAL; a posicao difere ate fracao de pixel em closes de malha
  com skinning. O declive 1 cobria; o A281 baixou para 1/256 px (caixa verde sob o chao) e os buracos apareceram.
- O "invariant" que o SPIRV-Cross poe dentro do bloco gl_PerVertex nao chega ao propagate_invariance do Mesa do UAM
  (0 instrucoes PRECISE no TGSI). Um "invariant gl_Position;" global chega: so a cadeia da posicao fica precise (VS
  com skinning testado no uam do PC: 286 instrucoes PRECISE, 29 MAD ainda fundidas, 6336 -> 6528 bytes).
- A299 (f0f370c6, instalado): a linha e inserida depois do bloco em todo VS (36 de 36 VS do AOT tem o bloco; no
  console 0 sem bloco, 84 programas 0 falhas); versao do tcache com 0x800. sdmc:/switch/gow3/dk_vs_no_invariant
  desliga. Closes da abertura limpos com o declive do A281 (0.004), FPS igual (52-60 na cena).
- O cache AOT continua para ser gerado de novo no PC (versao do tradutor e agora tambem a do tcache).

## 2026-12-08 — [Y] acima de 60 min; A300 (CPU no clock do jogo durante o [Y])

- A299 enviada ao GitHub (3c33b2c). Usuario: menu ok; [Y] passando de 60 min.
- Lista do [Y] agora: 91070 programas (receitas + contrato A274 + proprios), 183 blocos de 500; ~0,04 s por programa
  em 3 threads = ~1 h do zero. A299 mudou a versao do tcache: blocos feitos antes sao refeitos (checagem A220).
- Os clocks so eram aplicados pelo watchdog do jogo (x64_watchdog_start, depois do menu): o [Y] rodava com a CPU no
  clock do sistema (1020 MHz). A300 (6275a74a, so main.c, NAO instalada/medida): precompile_clock() chama
  nx_clock_tick no inicio do [Y] e a cada 3 s nos callbacks de progresso; a tela/log mostram "CPU em N MHz".
  Mesma versao de tcache da A299 (so o launcher muda): blocos feitos com uma servem para a outra.
- Medicao A/B interrompida: a abertura pelo sys-botbase caiu no erro aleatorio de layout de memoria e o usuario
  estava usando o console; automacao parada.
- SD (2026-12-08): tcache_aot.bin 557 MB de versao antiga (ignorado), dksh_pack.bin 162 MB (cresce com modulos
  compilados no jogo, so trocado pelo [Y]/cache do PC), precompilado/work 72 MB + partes (~4,7 MB por bloco, ficam
  para retomar), rtdump/ 484 MB e glsl/ 4,5 MB (dumps de depuracao, podem ser apagados), nenhum .antigo.
- A300b (16f79569, instalada): A300 + conferencia de espaco antes dos blocos (aot_main.cpp: blocos por fazer menos os
  arquivos velhos deles + saida juntada, pelo tamanho real dos blocos feitos ou 10 KB/programa; main.c
  gow3_sd_free_bytes = fsFsGetFreeSpace; sem espaco para com "libere ~N MB") e CPU em uso na linha de progresso.
  Console: "SD: 7632 MB livres, a pre-compilacao precisa de ~1562 MB"; CPU 1785 MHz confirmada.
- Medicao (blocos diferentes, o [Y] pula os feitos): A299 0,04 s/programa (blocos 53-55, 64-73 modulos novos cada);
  A300b 0,04-0,05 s/programa (blocos 56-64, 65-153 modulos novos), ~50 min para os 66 mil restantes. O clock nao deu
  ganho visivel: o gargalo nao e a frequencia da CPU (a investigar: SD, memoria, travas).
- CRASH do [Y]: A299 caiu entre 60 e 90 s (bloco ~56) em gow3rp::_rpmalloc_heap_cache_insert (ramo de span grande,
  span_count corrompido) <- _rpmalloc_heap_cache_adopt_deferred, alocando no SPIRV-Cross; o registro anterior do
  crash.txt (provavelmente o [Y] do usuario) e _free_r <- rpmalloc_thread_finalize <- gow3_rp_thread_done no fim de
  uma thread do ConsolePreload. Os dois = cabecalho de span corrompido (uso depois do free ou estouro). A300b rodou
  4 min sem crash. O [+] pelo sys-botbase nao cancelou o [Y] (o pad do menu nao viu).
- A300b enviada (ef6de49).
- A301 (e163a2a0): rpmalloc_nx.cpp atomic_cas_ptr com release no sucesso (era relaxed, como o upstream). O unico uso
  publica um span na lista deferred do heap dono (_rpmalloc_deallocate_defer_free_span: span->free_list gravado e
  depois o CAS); o dono le com exchange acquire (_rpmalloc_heap_cache_adopt_deferred). Relaxed, o A57 pode mostrar o
  span antes do free_list: o dono toma um bloco de dentro do span pelo proximo span = os dois crashes (span_count de
  bloco -> indice fora do cache; "unmap" de bloco -> _free_r). x86 nao reordena gravacoes: as ferramentas do PC nunca
  viram. Assembly: 3 stxr viraram stlxr nos frees inline. A primeira abertura do A301 caiu com "o software foi
  fechado" ANTES de abrir o log (sem crash.txt nem relatorio do Atmosphere); a seguinte chegou ao erro de layout.
- A302 (d9dbd4ea): A301 + reabertura automatica no erro de layout: aberto pelo forwarder do Sphaira desta NRO
  (four_core_is_forwarder) e como Application, espera 2 s ([+] sai) e chama appletRestartProgram (processo novo,
  sorteio novo; o reload do SwitchWakerHD). Takeover: aviso manual como antes. sdmc:/switch/gow3/relayout_count para
  depois de 5 seguidas e zera num layout bom.
- Videos bonus (dump do PC): 18 BSF + XVAG + TXT em EXEC/CINEMATICS e EXEC/SOUNDS/STREAMS_PS4/CINEMATICS = 16,37 GB
  dos 48 GB (todos os .BSF: 21,2 GB).
- A302 no console: o erro de layout saiu na 2a abertura; "Reabrindo sozinho em 2 s" e o launcher voltou sem ninguem
  mexer. A tela "O software foi fechado porque ocorreu um erro" das aberturas de teste era o killGame do sys-botbase
  (o sistema mostra isso quando o processo e encerrado de fora), nao um crash: o gow3.log terminava no launcher.
- A302b: o launcher mostrava "CPU 1224MHz | GPU 768MHz | EMC 1600MHz" fixo no texto; agora aplica e mostra os clocks
  da aba Clock (precompile_clock) e diz "Atalho na tela inicial" quando aberto pelo forwarder.
- O A301 nao bastou: o [Y] do A302 caiu de novo no bloco ~80 (8 min), no mesmo lugar (_rpmalloc_heap_cache_insert por
  _rpmalloc_heap_cache_adopt_deferred).
- A303 (24ffcc5d), a causa: get_thread_id() do rpmalloc le tpidr_el0 no aarch64, e no Switch ninguem grava esse
  registrador (o libnx e o TLS do devkitA64 usam tpidrro_el0; objdump: nenhum msr tpidr_el0 no NRO). Todas as threads
  tinham id 0: o mesmo dono para todo heap (o free de outra thread ia direto para as listas do dono, sem o deferred,
  em paralelo com o dono) e toda thread era a "principal" (_rpmalloc_heap_release empilhava o heap orfao sem
  _memory_global_lock: duas threads saindo juntas quebravam a lista, e duas novas podiam adotar o mesmo heap). Agora
  tpidrro_el0 no Switch (como no iOS). O mesmo alocador roda nas threads do renderizador no jogo (A283).
  Resultado: [Y] inteiro sem crash, do bloco 80 ao 199 e a instalacao (o cache novo entrou, os antigos viraram .antigo).
- ASan no PC (tools/aot/build.sh com AOT_DEFS=-fsanitize=address, `gow3_aot paralelo`, 3 threads): 79789 programas
  sem erro de memoria. Dois estouros de pilha antes disso eram so o ASan (108 niveis de emit_block_chain num shader
  aninhado: no Switch sao 5 KB por nivel, ~0,6 MB dos 4 MB da thread); AOT_STACK_MB aumenta a pilha so no PC
  (o build do PC tambem define __SWITCH__: a guarda e GOW3_AOT_HOST). host_stubs.cpp ganhou gow3_rp_thread_use/
  gow3_rp_threads_set (A283), que faltavam para ligar a ferramenta do PC.
- O console entrou em repouso no meio do [Y] (uma hora sem apertar nada); o [Y] esperou e seguiu ao acordar.
  A305 (b3092bfc): appletSetAutoSleepDisabled(true) durante o [Y] e de volta no fim.
- A304 (videos bonus opcionais): EXEC/CINEMATICS/BONUS*.BSF e SOUNDS/STREAMS_PS4/CINEMATICS/BONUS*.XVAG (16,4 GB) podem
  ficar de fora do SD. Abrir (ou stat) um que nao esta la mostra por 6 s o aviso "Video bonus fora do cartao SD"
  (ui_notice_show em ui_choice.c, um painel de 760x150 com a fonte do sistema, desenhado pelo DrawPanelOverlay).
  sdmc:/switch/gow3/simular_sem_bonus faz os bonus faltarem sem apagar nada. No console (Tesouros > Videos >
  "A criacao de God of War III"): o aviso aparece, o jogo continua no menu a 60 FPS e responde; de novo na 2a vez.

## 2026-12-08 — A306: WADs compactados com LZ4 (feitos no PC, na etapa jogo do gerador)

- Formato (switch/include/wadz.h, switch/source/wadz.c): o mesmo nome de arquivo, cabecalho "G3WADZ01" de 64 bytes
  (bloco de 64 KB, tamanho original, numero de blocos, FNV-1a 64 do original em palavras de 8 bytes), um u32 com o
  tamanho guardado de cada bloco e os blocos em LZ4HC nivel 6 (um bloco que nao encolhe fica cru). O leitor le em
  lotes de ate 4 MB guardados, descompacta os blocos inteiros direto no destino e guarda um bloco de cache para as
  pontas. O jogo le os WADs em pedacos de 512 KB em sequencia.
- Leitura: hle_file.c (open "rb" de um .WAD tenta wadz_attach; read/lseek/fstat/stat usam o tamanho original) e a
  ferramenta do [Y] (tools/aot/aot_main.cpp: Map e ReadShaderBytes). WADs compactados e originais funcionam juntos.
- Primeiro teste no console com um [X] no launcher que compactava no SD: 6 WADs (os do menu e da primeira fase),
  184 MB -> 84 MB em 12 s, e o jogo leu todos do menu ao gameplay sem nenhum erro no log.
- Pedido do usuario: compactar nao e coisa do console, e da hora de gerar o NRO. O [X] saiu do launcher (main.c igual
  ao de antes) e a compactacao foi para a etapa nova `jogo` do scripts/pacote.py (a ultima, depois de pacote): monta
  out/jogo_sd/switch/gow3/game/CUSA01623 com a base e a atualizacao juntas, sem os videos bonus (A304) e com os WADs
  compactados por tools/wadz/wadz_pack.c (todas as threads; cada WAD e gravado como .tmp, lido de volta e conferido
  com o hash antes do rename). Rodar de novo so refaz o que mudou (data e tamanho; o tamanho original no cabecalho dos
  WADs). gerar.py: --jogo-em <pasta> (pode ser o proprio cartao), --sem-jogo, --com-bonus; na janela, duas caixas.
  O LZ4 da ferramenta do PC e o 1.10.0 vendorizado em third_party/lz4 (so lz4.c/lz4hc.c); o NRO usa a liblz4 1.9.3
  dos portlibs, que a imagem de build ja tem. wadz_compress/wadz_verify so existem fora do __SWITCH__.
- PC, todos os WADs da dump: 23,08 GB -> 14,68 GB (63,6%) em 8 min, 0 erros. A dump inteira tem 50,9 GB; sem os bonus
  (16,4 GB) e com os WADs compactados, ~26 GB (24 GiB, o "24 GB em vez de 48" dos READMEs).
- A306b (2d23ec02): o NRO sem o [X], instalado. O SD do usuario ficou com os 6 WADs do teste compactados (um NRO
  anterior ao A306 nao le esses 6).
- Etapa jogo de ponta a ponta (gerar.py com a dump, --jogo-em no disco de trabalho, 6 threads): 14,6 min, 5809
  arquivos copiados e 410 WADs compactados, 0 erros, 26,1 GB; sem nenhum .BSF/.XVAG bonus (os BONUS*.TXT pequenos
  ficam) e sem .tmp. Rodar de novo: "0 arquivos a copiar, 0 WADs a compactar" em 47 s.
- [Y] no PC (`gow3_aot paralelo`, com o leitor de verdade ligado) sobre essa pasta e sobre a dump original: a
  varredura saiu identica byte a byte (contrato.tsv, hashmap.tsv, lines.tsv, pairs.tsv: 408 WADs, 1265579 registros,
  91070 programas) e os 27944 shaders lidos como o ReadShaderBytes le (0x1000 antes, duas leituras) sao iguais nos
  dois tipos de WAD. O total final variou (79803 x 79732 programas; o ASan com os originais deu 79789) por uma coisa
  antiga da ferramenta, nao dos WADs: o registro do cache (r.spec, a chave do "repetidos") leva ponteiros do processo
  (bytes 0x7f.. que mudam com o ASLR a cada execucao), entao a deduplicacao por bloco muda de uma rodada para outra.
  Primeiro teste errado: a pasta de WADs sem o eboot.bin tres niveis acima (a ferramenta acha o contrato por ele).

## 2026-12-11 — padroes do lancamento

- Devolucao do pool de nivel (A276) DESLIGADA por padrao: com ela ligada o jogo caiu ao carregar o OLY230
  (2026-12-06) e o console de testes roda sem ela desde entao. Liga com sdmc:/switch/gow3/devolver_on ou live_cmd
  "devolver 1" (o arquivo devolver_off deixa de ser usado).
- Ajudantes de compilacao (dk_burst, A258) com padrao 0: os da A258b congelaram o jogo ~27 s num teste de estresse e o
  console de testes roda com 0 desde entao. sdmc:/switch/gow3/dk_burst 1 ou 2, ou live_cmd "burst N", ligam.
- Nenhum dos dois muda o hash do tradutor: os caches de shader continuam valendo.

## 2026-12-13 — modo de clock, tela inicial e idioma (A309)

- Retorno da comunidade: o overclock do jogo impedia o Horizon OC de valer. Com um gerenciador de clock (sys:clk,
  hoc:clk...) o jogo mandava o override dele com 1785/768/1600 a cada 3 s, por cima do perfil do usuario.
- gow3_nx.ini clock_mode: 0 padrao do projeto (como antes), 1 manual: o jogo nao define clocks nem procura o
  gerenciador, so le as taxas (clkrst). A troca vale na hora: para o manual, o jogo solta o override (sem
  gerenciador, volta as taxas de quando abriu). O arquivo clock_off antigo vira clock_mode=1.
- Menu, aba Clock: "Modo de clock" + CPU/GPU/memoria so mostrando a taxa em uso. A aba e redesenhada a cada 1 s (o
  sys-clk aplica na proxima volta dele) e nx_clock_get_mhz rele o clkrst a cada 0,5 s (antes so o tick de 3 s).
- Idioma (language: 0 automatico, 1 pt, 2 en, 3 es; automatico = idioma do console, pt/pt-BR -> pt, es/es-419 -> es,
  o resto en): tela inicial, menu de opcoes, titulos da lista de saves e aviso dos videos bonus. O texto do jogo segue
  as Opcoes do proprio jogo. gow3_tr(pt, en, es) em gow3_settings.h; cada .c define a sua macro L().
- Tela inicial reorganizada (Sistema / Jogo / Controles), "OlympusPort v0.1.0-alpha" (GOW3_VERSION vem do
  APP_VERSION do Makefile), "por devkakau", creditos. Contagem visivel de 30 s (era 10 s): [A] joga, [X] idioma e
  [-] modo de clock param a contagem. So ASCII (a fonte do console do libnx nao tem acentos).
- Console (sys-clk 2.0.1 instalado): Manual -> 1020/307/1331 (os do sistema) na tela inicial e no jogo, log "modo
  manual"; de volta ao padrao, 1785/768/1600. PT/EN/ES na tela inicial e no menu sem estouro de linha. A contagem ate
  0 abre o jogo. A309d (ca04ad24) instalada; o gow3_nx.ini do usuario ficou igual + clock_mode=0 e language=0.

## 2026-12-14 — sombra de contato, medida das particulas e touchpad no [-] (A311)

- Menu de pausa do jogo (Continuar, Opcoes, Modo Foto, Reiniciar do ultimo checkpoint, Sair): no PS4 abre com o
  clique na METADE DIREITA do touchpad (a esquerda e o modo foto). O jogo le a posicao do toque (f_0x20c350 copia os
  botoes e os dois toques do ScePadData); o [-] ja mandava o bit 0x100000 (o log mostrava "botoes 0x00100000"), sem
  dedo nenhum, e nada abria. hle_pad.c fill(): com o bit, um toque em x 1440/1920, y 471/943 (id novo a cada
  clique), que fica 50 ms depois de soltar (o jogo age na soltura com o dedo ainda no touchpad; GOW3rehooked
  controller.h m_touch_linger, o Back deles e o mesmo toque a direita). Console: [-] abre a Pausa; [+] continua o
  menu Fortalecer; [+] e [-] juntos continuam abrindo o nosso menu, sem a pausa por tras.
- Sombra de contato (WBCascade.fx DropShadow, PS 0af8e41d308ba65e, GOW3rehooked a44bf95): atras do objeto a
  profundidade do projetor fica negativa e o passe escurecia ate a borda do quad (blocos de sombra nas lutas de
  Helios e do ciclope). Depois do v_mad_f32 v1 do pc 53, v1 = mix(1, v1, smoothstep(0, 0.005, v3)).
  Mecanismo novo: switch/gpulib/shim/gow3_fx_patches.h (tabela por hash do codigo, o mesmo FNV do ShaderCode) +
  Translator::Gow3FxAfter(pc em dwords) chamado depois de cada instrucao; Info::gow3_code_hash vem de TranslateProgram.
  Tudo dentro de GOW3_HASH_IGNORE: o hash do tradutor continua 0xa0dd0c9fb73dd4c5 e os caches valem. O programa
  corrigido usa uma chave salgada (Gow3Fx::CacheCode no TKey e no indice do AOT): a traducao antiga nao e achada e ele
  e traduzido de novo uma vez (log: "programa 15 ... (sombra de contato, corrigida)", 1 traduzido, o resto do cache).
  Mudar uma correcao = mudar o sal dela.
- Particulas (GOW3rehooked 5fd0e9e: distortion/soft/diffuse com descarte cedo, LOD 0, sem a recodificacao sRGB):
  antes de portar, medida. live_cmd "skipfx N" deixa de fora os draws (bit 0 distortion, 1 soft, 2 diffuse, 3 a
  sombra); o log nomeia esses programas. Camara da Chama, A/B "skipfx 0 | skipfx 7" 60 s: 34,82 x 34,89 fps (~1900
  draws de particula por 6 s): nada ali. Falta medir numa luta (bench_luta.py --ab "skipfx 0 | skipfx 7"); so vale
  portar se o teto que o skipfx mostra for grande.
- A311 (acdff3a5, instalada, out/builds/A311_sombra_touchpad_acdff3a5).

## 2026-12-14 (continuacao) — particulas medidas, camera do Poseidon, caes do HDS600 e push kick (A312)

- Particulas: bench_luta.py 90 s na luta do Helios (save "Cidade de Olimpia") com --ab "skipfx 0 | skipfx 7":
  28,79 x 28,64 fps (draws 25,7 x 25,5 ms por quadro), e o skipfx tira mesmo o fogo dos braseiros e os rastros das
  laminas. As particulas nao pesam no Switch: a otimizacao delas do GOW3rehooked (5fd0e9e) fica de fora.
- Camera da luta com Poseidon x GOW3rehooked 45eeda3 (StepFrame): nao portado. O passo deles fica em 1 quadro
  enquanto a folga do relogio cabe na fila de 2 quadros e o perdao so age em quadros de ate 1 vblank; com o nosso
  quadro estavel de ~2 vblanks (30 fps) a folga fica presa em 2 e o passo aplicado e o medido, igual ao de hoje. A
  causa ja vista na A270/A272 continua: picos de GPU (~50 ms a cada ~0,7 s na luta) e a variacao do dt.
- Caes do HDS600 (GOW3rehooked ea3b6af, issue 130 deles): o ExitSensor1 segue um osso que desce abaixo do chao na
  animacao de surgimento, os caes saiam do volume, disparavam evtDieGrp e morriam ao surgir. hle_file.c
  patch_gameplay_assets: depois de cada leitura, o volume, a esfera e a malha da zona (big-endian) descem de -33 para
  -35, conferindo cada valor antes (outra versao do arquivo fica intacta); log "[FILE] HDS600.WAD: sensor de saida
  dos caes estendido". Conferido offline no HDS600.WAD do SD (bloco 586 do G3WADZ01): os 8 valores e os dois nomes
  batem. Sem teste no jogo (nenhum save ali).
- Push kick (GOW3rehooked 733863d, issue 116 deles): o SCR_ChargedPress (f_0x12bce0) segura a carga quando o tempo da
  animacao mais dois passos de f_0x1517b0 chega ao fim; acima de 30 fps a janela encolhe e o Kratos chutava sozinho
  com X seguro. scripts/game_hooks.py, 0x12bf2a: o passo de 29,97 Hz quando o quadro e mais curto. A versao nova
  deles (edd4efd/117ba36: taxa recalculada em tempo de clipe + vigia que destrava a animacao) nao foi portada: chama
  funcoes do jogo e no nosso ritmo (<= 30 fps em luta, passo limitado a 4 quadros = 66,7 ms) a janela ja cobre.
- Erro evitado: o game_hooks.py da arvore de trabalho tem os ganchos de diagnostico do som (A307, scream_log.c), que
  nao estao no repositorio publico; copiado para out/verif_publico o link falhou. O publico leva so o do push kick.
- A312 (dfc24c90, instalada, out/builds/A312_caes_pushkick_dfc24c90).

## 2026-12-14 (continuacao) — gpuperfil: tempo de GPU por programa, VS rapidos que se perdiam e quem segura a luta (A313)

- Ferramenta nova: live_cmd "gpuperfil N" mede N quadros (um a cada 30) draw a draw: um carimbo com espera pela GPU
  ociosa antes de cada draw (so nesses quadros), a oclusao pela pre-passada funcionando como sempre e o quadro enviado
  inteiro no present (sem envio parcial: a GPU esperando o proximo envio caia no tempo de algum draw). No inicio de
  cada um, 16 carimbos vazios medem o custo fixo do carimbo (0,7 us), descontado de cada draw. Soma por programa, por
  tipo de draw (EQUAL, escrevendo/testando profundidade, sem profundidade), draws sem amostra e o laco de luz (voltas
  por vertice de LightCullApply, VS rapido ou nao). Log "[deko3d] gpuperfil..." e sdmc:/switch/gow3/gpuperfil.tsv;
  tools/gpu_perfil.py baixar|mostrar|comparar (compara dois .tsv casando os programas pelo codigo).
- tools/bench_luta.py: --cmd "linha" (mais um comando no inicio, o sys-botbase so atende um cliente) e --entrar: o save
  "Cidade de Olimpia" (4o da lista) comeca numa caverna, NAO na luta (nao e bug de carregamento: mesmo save e mesmos
  WADs); a entrada sai da caverna (esquerda e depois frente ate uma cena curta), pula duas vezes planando e espera a
  cena do tita; a luta comeca na praca.
- Achado 1 (bug, corrigido): 91 de 403 programas com laco de luz nunca tinham o VS rapido do plano A ("modulo do VS
  rapido nao esta no SD"). O registro da verificacao (luzes_verificadas.bin) era gravado na verificacao, antes de o
  VS rapido compilar (a compilacao espera a fila do UAM vazia): uma sessao que fechava antes deixava o registro sem o
  modulo, para sempre. Agora o registro vai para o SD so depois de o VS rapido compilar; e um registro sem modulo faz
  o programa ser verificado de novo (gera e salva o VS). Na luta do Helios: 312 -> 411 programas com o VS rapido,
  0 falhas. Custo por mil vertices nos programas que ganharam: 47,3 -> 38,6 us (medido draw a draw).
- Achado 2: no quadro normal o laco de luz quase nao pesa. A/B na luta (bench_luta.py 180 --ab): luzrapida 1 x 0 =
  28,22 x 27,80 fps; eqlights 0 x 1 (lacos zerados, iluminacao errada, so medida) = 27,19 x 27,61 fps. Os 16-17 ms
  de 12-01 eram do quadro capturado, em que cada draw espera o anterior.
- Achado 3: a luta esta presa na CPU da thread de renderizacao, nao na GPU. Nos trechos pesados: submit 28-34 ms por
  quadro + 4-8 ms esperando o jogo, present ~1,3 ms, espera pela cerca da GPU 0 ms; a GPU "ocupada" 35-38 ms so
  acompanha os envios parciais. Os draws na CPU: vertices ~7 ms (BindVertexInputs ~4), texturas ~6 (BindTextures ~4),
  programa ~6 (ProgramSpec ~3,7), buffers ~5 (BindStageBuffers ~3,6, RefreshFlatBuf ~3,2), chamada ~1,7, estado ~1,5,
  alvos ~1; ~1.700-2.400 draws por quadro. O perfil (serializado) mostra para quando a GPU virar o limite: laco de
  luz ~55%, pre-passada (programa 13) ~10%, DOF (programa 50, PS de 226 registradores) 3,3 ms num draw so.
- Builds: A313 d67cdf25 (gpuperfil), A313b 6d0e5c28 (oclusao ligada, desconto do carimbo), A313c 12e06dc1 (VS
  rapidos), A313d ad3cda3d (quadro do perfil inteiro), instalada.

## 2026-12-14 (continuacao) — A314/A315: escritas no anel de upload (sem ganho, desfeitas)

- Perfil da thread de renderizacao na luta do Helios (amostragem de 100 Hz, janelas da luta): o custo por draw e uma
  cauda longa, nenhuma funcao passa de ~8%. As escritas no anel de upload (copias dos buffers do jogo + zeros ate 256
  bytes, ~4,4 MB por quadro) somavam ~9%: memmove 6,2% e os zeros 3,0%.
- A314: zerar o fim de cada upload com stores NEON proprios em vez do memset (que usa DC ZVA): mesmo custo, 3,0% x
  2,9%; o caro e escrever em memoria sem cache, nao o jeito de zerar. E set_regs (hle_gnm.c) com um memcpy so: o
  custo so mudou de lugar (process_pm4 7,1% -> 5,0% + 2,3% de memmove); o caro e ler o fluxo de comandos do jogo.
- A315: o anel de upload em memoria com cache da CPU, limpo da cache (dkMemBlockFlushCpuCache) antes de cada um dos 5
  envios a GPU. Imagem correta; o Upload caiu de 1,32 para 0,95 us por draw e a limpeza custou ~0,33 ms por quadro.
  Mas no A/B na mesma build (arquivo dk_upload_uncached, mesma luta) o custo total por draw ficou igual: 16,32 us
  com cache x 16,28 sem; as outras fases subiram (texturas). Provavel: 4 MB de escritas com cache por quadro tiram da
  L2 (2 MB) os dados que o resto do draw usa. A comparacao anterior (16,80 -> 16,34) era entre builds e sessoes
  diferentes e enganou. O memmove que sobra (6,3%) e a leitura dos buffers do jogo, nao a escrita.
- Tudo desfeito; fica o registro. O que sobra caro: as buscas de faixa de vertices (CachedRangeFor/RangeLookup: duas
  faltas de cache dependentes por buffer, ~2,8%), a verificacao densa das texturas (TextureDense ~3,2%, poderia ir
  para uma thread no nucleo 3) e a leitura dos buffers do jogo. Para segurar 30 fps na luta falta ~10% do quadro;
  cortes de 1-3% somam devagar e sao dificeis de medir (a luta varia 1-2 fps entre rodadas): dividir a gravacao dos
  draws entre threads e o passo maior.
- Para medir: A/B so na mesma build (live_cmd ou arquivo de opcao), nunca entre builds. bench_luta.py: o save
  "Cidade de Olimpia" nem sempre comeca na caverna (as vezes ja na luta, e ai o --entrar passa do ponto); "Reiniciar
  do ultimo checkpoint" no menu de pausa volta para a borda acima da praca. O menu principal as vezes perde o
  primeiro botao, e o video de abertura as vezes so pula com B e depois +. Conferir com captura.
- Builds: A314 973371e5, A315 90b76b77, A315b 074ab865 (so o anel com cache, usada no A/B).

## 2026-12-14 (continuacao) — A316: verificacao densa das texturas com periodo adaptativo

- Medicao so com A/B dentro do jogo (bench_luta.py 180 --ab, mesma luta e mesma build; "draws" = tempo da thread de
  renderizacao nos draws por quadro):
  - vmin 1024 x 256 (faixas pequenas de vertices para o cache): 29,00 x 28,86 fps, draws 22,9 x 22,7 ms. Nada.
  - tstable 8 x 32 (amostra das texturas estaveis mais espacada): 28,00 x 27,85 fps, draws 26,4 x 26,6 ms. Nada.
  - tdense 64 x 1024 (limite: verificacao densa 16 vezes mais rara): 28,66 x 29,08 fps, draws 20,2 x 18,3 ms. A
    verificacao densa custa ~1,9 ms por quadro, mais do que o perfil sugeria (TextureDense ~3,2%).
- O que a verificacao densa pega: 126 reescritas em 85.780 verificacoes numa sessao, quase todas planos de video
  (1920x1080 fmt 1 e 960x540 fmt 3, os buffers do decodificador), que dai em diante sao verificados todo quadro.
- A316: periodo adaptativo. Uma textura que a verificacao densa nunca pegou (e que nao e "plain", as pequenas sem
  compressao como os atlas de fonte, que seguem a cada 4 quadros) passa a ser verificada a cada 128 quadros depois de 4
  verificacoes limpas e a cada 256 depois de 8; uma recarga recomeca do 64. live_cmd "tdensemax N" (64 = como antes) e
  "tdense N" (o periodo base).
  - Primeira versao so para as texturas estaveis (nunca mudaram nem pela amostra): tdensemax 64 x 256 = 26,40 x 26,67
    fps, draws 28,4 x 28,1 ms, so 0,3 ms. O custo esta nas texturas recarregadas no mesmo endereco (streaming), cuja
    troca a amostra ja ve.
  - A316c (todas as que a densa nunca pegou): tdensemax 64 x 256 = 27,33 x 27,79 fps (+1,7%), draws 27,5 x 26,8 ms.
    Na sessao, as 18 deteccoes da densa com periodo maior que 4 foram todas planos de video com periodo 64; nenhuma
    textura com periodo relaxado (128/256) foi pega mudando.
- Builds: A316 e8ef84ca (tdense), A316b 88d6ba42 (so estaveis), A316c 0313b6ed (a do commit, instalada).

## 2026-12-14 (continuacao) — A317: o erro da GPU na luta do Skorpius (issue #2) e a trilha da GPU

- Issue #2: dois Switch Lite param na luta do Skorpius com "ERRO NA GPU (fila em erro)"; a imagem congela, a musica e o
  log seguem. Logs de v0.1.0 (build de 12/12) e v0.1.1 (13/12), entao nada do A314-A316.
- O que os dois logs tem em comum:
  - o mesmo ponto da luta: camera em (-149, -29, -318) e (-147, -31, -316), depois do CAV300-TOOTHPULLSUCCESS;
  - a mesma sequencia de programas antes do erro: variantes "para outros descritores" dos programas de orb ca81058d e
    6d8c3d18, depois uma variante do orb 47c69dd0 (PS 47c69dd0da214724), e o erro ~150 frames depois;
  - nenhum aviso antes (anel de upload no maximo 12,7 de 40 MB, comandos 2,5 MB, texturas no orcamento de 384 MB sem
    recusa, heap com 340-600 MB livres);
  - os dois logs terminam ~9-10 s depois do erro, sem mensagem de saida.
- O log de release nao dizia mais nada: o deko3d de release le o erro do canal (Queue::checkError) e guarda so "em
  erro"; o "Ultimo draw" so existe com dk_debug. Uma falha de pagina da GPU costuma fechar o processo (relatorio
  2520-0000, logs 89-90); aqui ele seguiu vivo, o que aponta mais para lista de comandos recusada, erro de metodo ou
  tempo esgotado, mas sem o tipo nao da para separar.
- A317 (diagnostico, sem mudar o que e desenhado):
  - erro do canal: QueueFailed le a notificacao (info32: 8 tempo esgotado, 31 falha de pagina, 32 PBDMA...) e a
    informacao do erro do NvGpuChannel que fica dentro da DkQueue (+0x18; estado em +0x10, conferido = 2), pela ponte
    gow3_sys_gpu_channel_error (gow3_dk_sys.cpp), e decodifica como o deko3d de depuracao: falha de pagina com
    endereco e leitura/escrita, erro de metodo, lista recusada, tempo esgotado;
  - trilha da GPU: a CPU guarda num anel de 8192 o que foi cada draw, dispatch e blit de apresentacao (programa, VS,
    PS, frame) por numero de serie; a cada 4 draws, e em todo dispatch e blit, o numero vai para um bloco de 4 KB
    quando a GPU termina o que veio antes (dkCmdBufReportValue, relatorio em pipeline, sem espera). No erro, o log
    mostra ate onde a GPU terminou, os 12 itens seguintes um a um e os programas dos 116 depois: o culpado esta entre
    os primeiros em andamento. live_cmd "trilha 0|1"; dk_no_trilha desliga;
  - live_cmd "gpufalha 1": uma copia do endereco de GPU 0x1000 (sem mapeamento) depois do proximo draw, para testar o
    relatorio.
- Teste no console (luta de Helios, "gpufalha 1"): "erro do canal: falha de pagina da GPU (info 0x00001840) no
  endereco 0x1000, leitura" e "trilha da GPU: terminado ate #8825928 ... draw do programa 13", com a copia ruim gravada
  depois do #8825931 (o 3o da lista "em andamento"). A notificacao nao vem (a chamada da libnx falha); a informacao do
  erro basta. Na primeira versao (marcador em todo draw) o ultimo terminado era exatamente o draw da injecao.
- O sistema fecha o jogo ~7 s depois da falha de pagina injetada ("O software foi fechado porque ocorreu um erro"),
  com o log e a musica seguindo ate la: 213-215 frames depois do erro. Os logs da issue seguem 271-282 frames (a 60
  fps no ini) e acabam sem mensagem de saida: o mesmo quadro. O erro do Skorpius deve ser uma falha de pagina da GPU.
  Candidato conhecido: leituras de storage buffer fora do limite (o UAM tira a verificacao de limite; no PS4 a leitura
  fora devolve 0; aqui ela passa do fim da faixa e, alem da folga de 16 MB, cai fora do mapeamento). A trilha vai dizer
  o programa no proximo log.
- Custo (A/B na mesma luta, bench_luta.py 180): marcador em todo draw, trilha 1 x 0 = 24,95 x 25,16 fps, draws 32,7 x
  32,2 ms (~0,5 ms); a cada 4 draws (A317b, a do commit) 25,35 x 24,81 fps, draws 32,5 x 32,6 ms: nada mensuravel.
- Sem save perto do Skorpius aqui (o mais adiantado, "Camara da Chama", esta em Oly100; a luta e em Cav300).
- Builds: A317 61336295 (marcador em todo draw), A317b 5ed904c8 (a do commit, instalada).

## 2026-12-15 — A318: o erro da GPU no Skorpius era o deko3d reservando 5 palavras e escrevendo 6 (issue #2)

- Log novo da issue #2 (v0.1.2-alpha, com a trilha) e o save de antes da luta (salvamento automatico "洞穴", Cav300,
  5h25 de jogo). O erro nao era falha de pagina:
  "erro do canal: erro de metodo (irq 0x00100000) [b197:7c4] = 0x200308e0; palavras: 00000002 00100000 00001f10
  00000000 200308e0 0000b197 00000000 00000000", depois de CAV300-OUTOFICARUSSUCCESS, frame 21374.
  - b197 e a classe 3D; o metodo 0x7c4 e VertexArrayLimit[2], a metade de cima do limite do stream de vertices 2
    (engine_3d.def: 0x7C0 VertexArrayLimit array[16] iova). So os 8 bits de baixo valem: o valor foi recusado.
  - 0x200308e0 nao e um endereco: e um cabecalho de comando (incremental, 3 palavras, subcanal 0, metodo 0x8E0
    ConstbufSelectorSize), o de dkCmdBufBindUniformBuffer. A GPU leu um comando no lugar de um dado.
- A causa, no deko3d 0.5.0 (third_party/deko3d e a libdeko3d.a do devkitPro, conferido no ELF: `add w3, w3, w3, lsl
  #2` = 5 x numBuffers na reserva, 24 bytes por buffer no laco): dkCmdBufBindVtxBuffers reserva 5 palavras por buffer
  e escreve 6 (Start e Limit, cada um cabecalho + iova). O CmdBufWriter sem verificacao nao confere o espaco a cada
  comando, e a CmdBuf do usuario nao tem palavras reservadas no fim do bloco. Com 3 buffers e exatamente 16 palavras
  livres no bloco, a reserva de 15 passa e as 18 palavras vao ate 2 alem do fim. O AddCmdMemory entregava o bloco
  seguinte logo depois, entao o proximo comando (o buffer de constantes do LightCullApply, cabecalho 0x200308e0)
  sobrescrevia essas 2 palavras, que ainda estavam no trecho enviado a GPU: a metade de cima do limite recebia o
  cabecalho. Com 17 livres so a metade de baixo vazava (limite errado, sem erro); com 1 ou 2 buffers nao ha como
  vazar a palavra de cima. Draws com 3 buffers de vertices sao raros (nenhum na cidade de Olimpia nem na sala dos
  soldados: o teste abaixo, sem completar ate 3, nunca disparou), e a luta do Skorpius tem varios: por isso o mesmo
  ponto nos dois consoles e nas tres versoes, mesmo com a trilha mudando onde os blocos acabam.
  Nas outras funcoes de bind/draw usadas por frame a reserva cobre o que e escrito (uniform, storage, texturas,
  imagens, VtxAttribState, VtxBufferState, indices, draws). dkCmdBufSetScissors reserva 3 e escreve 4 por scissor,
  mas so e chamada com 1 (reserva 3 so passa com 4 livres).
- A318 (gow3_render_dk.cpp):
  - os buffers de vertices sao ligados um por chamada (reserva 5 com no minimo 6 livres: sempre cabe); live_cmd
    "vtxum 0" volta a uma chamada para todos;
  - AddCmdMemory deixa 256 bytes sem uso depois de cada bloco (CmdGuard): uma reserva curta de outra funcao vaza para
    a folga, que nunca e reaproveitada, e nao para o bloco seguinte;
  - live_cmd "cmdborda 1": no proximo bind de vertices (completado ate 3 buffers, os streams a mais desligados pelo
    VtxBufferState ja gravado) a CmdBuf fica com exatamente 16 palavras no bloco e o bloco seguinte comeca logo
    depois (le m_cmdPos/m_cmdEnd da CmdBuf do deko3d 0.5.0 em +112/+120).
- Teste no console (save da cidade de Olimpia, caverna): com a correcao, 5 x "cmdborda 1" dispararam ("3 buffers de
  vertices com 16 palavras no fim do bloco ... vtxum 1") e o jogo seguiu normal; com "vtxum 0", uma "cmdborda 1" deu
  na hora "erro de metodo (irq 0x00100000) [b197:7c4] = 0x200308e0; palavras: 00000002 00100000 00001f10 00000000
  200308e0 0000b197 00000000 00000000", identico ao da issue, e o sistema fechou o jogo ("O software foi fechado
  porque ocorreu um erro").
- A conclusao da A317 (falha de pagina) estava errada: o fim do log ~9 s depois vale para qualquer erro do canal.
- Builds: A318 f01cbc7f (injecao so com 3 buffers), A318b 26e1673f (a do commit, instalada).

## 2026-12-15 (continuacao) — A319: canal do corte de camera depois da reamostragem (GOW3rehooked ac5499e)

- Issue #2 confirmada pelo usuario na v0.1.3-alpha (c6356e2b) com o save do relator: sessao de 952 s pela luta do
  Skorpius, passando do CAV300-OUTOFICARUSSUCCESS (onde dava o erro) ate SCORPIONDEATHSEQUENCE/FINALICEEXPLO e os
  checkpoints seguintes (Cav300_CamF40Lb, Cav300_CamC00X), sem erro da GPU, 30 fps no fim.
- Issue #3 (perseguicao ao Hermes, simbolo de carregamento girando ao escorregar pela parede): sem log; pedidos o
  gow3.log (apagado a cada abertura: copiar antes de abrir de novo), a versao, como o jogo foi ao SD e o save.
- PENDENCIAS.md atualizada (15/12): resolvidos Skorpius, menu de pausa, sombra de contato, caes, chute carregado e o
  corte de camera; nova a issue #3; desempenho: nas lutas o limite e a CPU da thread de GPU.
- A319 (pendencia "corte de camera nas cutscenes com passo variavel"): f_0x14f890 (ResampleCameraCut no
  GOW3rehooked; so chamada de f_0x1538d0 em 0x153916, controlador com canal de corte) reamostra a pose de uma
  cutscene cujo canal de corte ctl+0xf0[ctl+0x12c] e fracionario (dentro do intervalo de chave de 30 Hz que tem um
  corte de camera): meia chave antes ou 1,5 depois do corte. Ela sobrescreve o canal, e o teste do quadro seguinte e
  canal - floor(canal da ultima avaliacao) (ctl+0x128). Um quadro que cai no mesmo intervalo depois de uma
  reamostragem que passou do corte (dois quadros por chave: o nosso passo variavel acima de 30 fps, ou animacao
  lenta) ve diferenca negativa, pula a reamostragem e mostra os dois planos misturados por um quadro (camera no meio
  do caminho, sem sombra; inicio da cidade de Olimpia, Gaia/Kratos).
  - scripts/game_hooks.py: a chamada em 0x153916 passa por gow3_cut_resample (x64ctx.c), que guarda o valor do canal
    do quadro, chama f_0x14f890 e devolve o valor. Antes do live_calls: a chamada mantem todos os registradores.
  - live_cmd "cortecam 0|1"; a linha [MOTOR] (a cada 300 quadros) conta as reamostragens e os canais devolvidos.
- Teste no console (A319 6f0c4c96, save da cidade de Olimpia, saida da caverna, cutscene do tita e a praca do
  Helios): f_0x14f890 e chamada em todo quadro para os controladores com canal de corte (300-4800 chamadas a cada 300
  quadros; ela mesma decide se reamostra); em toda a sessao a reamostragem sobrescreveu o canal 1 vez, devolvido pelo
  gancho. Imagem e jogo normais ate a praca. O quadro misturado nao da para ver por captura (dura um quadro).
- scripts/referencia.json: o codigo de referencia estava no 537bf25; o gancho do chute carregado (6eb7f83) mudou o
  codigo sem regrava-lo, e quem gerou a v0.1.2/v0.1.3 viu "codigo: DIFERENTE do build testado". Regravado com a
  A319 (so o "codigo" muda: 173298a0...).
- Builds: A319 6f0c4c96 (testada), A319b d085e768 (= A319 com o rotulo "chamadas" no [MOTOR]; a do commit, instalada).

## 2026-12-15 (continuacao) — leitura de cada musica no log (A320) e as issues #3 e #4

- Issue #2 fechada: o relator confirmou que a luta do Skorpius passa na v0.1.3-alpha.
- Musica (PENDENCIAS item 2): o usuario jogou um jogo novo ate depois do Poseidon (822 s) sem distinguir se houve
  duas musicas. No log, o arquivo do loop e o da musica seguinte ficam abertos juntos ate a fase seguinte em cada
  troca (POS05003L com POS05004E, POS20004L com POS22501E, POS40001L com POS40002E de 641 a 761 s). Arquivo aberto
  nao e musica tocando: falta saber se o loop continua sendo lido.
- O "SCREAM Error: cause 11" dos logs nao e a causa: e um som do proprio jogo (banco GEN1) que sorteia um numero e,
  na maioria das vezes, pula para um marcador que nao existe e para ali (toca so as vezes); igual no PS4, onde a
  mensagem e muda.
- A320 (switch/source/hle_file.c): as leituras de cada .XVAG da pasta MUSIC sao somadas, e a cada 10 s (quando uma
  musica e lida) o log diz quanto cada musica aberta leu: "[MUSICA] lido em 10.2 s: BAS20001L 544 KB; BAS20002S 0
  KB;". Teste no console (luta da praca do Helios, 200 s): uma musica tocando le ~544 KB a cada 10 s; a seguinte fica
  aberta com 0 KB ate o loop fechar e entao passa a ser lida. Sem sobreposicao nesse trecho.
- Issue #3 (perseguicao ao Hermes, v0.1.0, arquivos baixados prontos): o log mostra
  "open(/app0/EXEC/WAD/PS4_LE/R_W_SOUL2.WAD) -> nao encontrado" e depois o jogo segue desenhando a 30 fps com a
  camera parada (esperando o arquivo). Na copia completa (a do console de testes) existem R_W_SOUL0 a R_W_SOUL4. O
  save enviado e de "A Chama do Olimpo" (8:38), depois da perseguicao. Falta: avisar na tela o arquivo que nao foi
  achado.
- Issue #4: crash na sequencia do medo do Kratos (perto do fim), sem log ainda.
- Build: A320 ff7bbaca (out/builds/A320_musica_leitura_ff7bbaca, instalada).
- A321 (issue #3, prometido na resposta): um .WAD que o jogo abre e nao esta no cartao mostra um aviso na tela por
  120 s ("Arquivo do jogo faltando": o caminho e "gere de novo pelo gerador ... a partir da sua copia", pt/en/es) e
  uma linha no log ("[FILE] arquivo do jogo faltando: ..."). So WAD: nos logs guardados aqui nenhum WAD falta numa copia
  completa; faltam normalmente as legendas .TXT das cutscenes e HD_BATTLECRY_02-POS.XVAG (o jogo pede e nao existe).
  sdmc:/switch/gow3/simular_wad_faltando com o nome de um WAD (R_HARPY10.WAD) o faz faltar, para teste, sem apagar
  nada. Teste no console (b661230b, save da cidade de Olimpia): com R_HARPY10.WAD simulado o carregamento para com o
  omega girando (como na issue #3) e o aviso aparece; sem a simulacao o save carrega normal e nao ha aviso.
- Build: A321 b661230b (out/builds/A321_wad_faltando_b661230b, instalada). AUTOSAVE do usuario ("Monte Olimpo")
  conferido igual ao backup antes e depois dos testes.
- Musica, jogo novo no console (A321, Espartano, o Kratos lutando sozinho 210 s na primeira luta da Gaia;
  out/capturas/gow3_musica_jogonovo.log): a musica seguinte e aberta antes, le ~255 KB (o buffer) e fica em 0 KB ate a
  anterior fechar; so entao e lida a ~544 KB por 10 s (POS05005I -> POS05001L -> POS05010L, com POS05007I esperando).
  Nunca duas a ~544 KB na mesma janela. O caso suspeito do log do usuario (POS05003L e POS05004E abertos juntos de
  140 a 281 s e fechados juntos na troca de fase; o mesmo com POS40001L/POS40002E no Poseidon) vem depois, na subida
  pela Gaia, onde o teste automatico nao chega. As linhas [MUSICA] nesse ponto dizem se o final esperou para sempre
  (0 KB) ou se os dois tocaram.
- O jogo novo gravou o AUTOSAVE; o do usuario ("Monte Olimpo" 0:13:22) foi devolvido do backup e conferido.
- Scripts de teste do console recriados em out/teste_console/con.py (o scratchpad foi apagado pelo sistema, com os
  logs do dia; as conclusoes estao aqui).
- A322 (duas musicas ao mesmo tempo; causa achada e corrigida). Cada contexto de som do jogo guarda em +0x11d quantas
  instancias tem com som vivo. O job de som (f_0x1d8230, numa thread de trabalho, sob a trava do Scream) zera esse
  contador em 0x1d8434 e reconta instancia por instancia (0x1d9451). A thread do jogo le o contador sem trava em tres
  lugares: o controle de musica (f_0xc8ac0) a cada quadro em 0xc8cf6 (se le 0, "esquece" a peca: estado 0); a peca
  nova em 0xc917f (so para a anterior se o contador for maior que 0); e o som de nado em loop em 0xde033. Lido no
  meio da recontagem, o contador da um 0 que nunca foi verdade. Com a peca esquecida, a cena (f_0xca220, antes do
  video do Poseidon) nao para a musica, so a pausa durante o video; depois dele a musica seguinte toca junto. A peca
  nova do mesmo controle tambem nao para a esquecida, por isso acontece em varios pontos do jogo. No PS4 a janela e de
  microssegundos; aqui a recontagem e mais lenta e a thread pode perder o nucleo no meio dela, por isso e de vez em
  quando.
- Prova no console (jogo novo, luta da Gaia ate o video do Poseidon): uma build de teste que segura a recontagem 4 ms
  so nos contextos de musica fez o controle esquecer as 4 pecas segundos depois de comecarem (menu_loop, POS05005I,
  POS05001L, POS05010L), e depois do video POS05001L e POS05010L foram lidas juntas (~550 KB cada a cada 10 s), igual
  ao log do usuario. A mesma build com a correcao: o controle so solta a peca quando o contexto nao tem instancia, e
  POS05001L tocou 440 s sem ser esquecida. Build publica sem a janela: no video POS05001L fecha e so POS05010L e lida
  depois (543 KB a cada 10 s).
- Correcao (switch/source/som_contador.c e 5 ganchos em scripts/game_hooks.py): antes do zero o contador e guardado no
  byte de preenchimento +0x11f do contexto (nenhum codigo do jogo usa esse byte); no fim da passada (0x1d94d6) os dois
  voltam a ser iguais; os tres leitores usam o maior dos dois. Fora da recontagem e o valor do proprio jogo; dentro
  dela o leitor ve o valor de antes em vez do 0 falso.
- Build: A322 49b1c40c (out/builds/A322_musica_contador_49b1c40c, gerada do repositorio, instalada). AUTOSAVE do
  usuario devolvido do backup e conferido.
- scripts/referencia.json: o "codigo" regravado com a A322 (44c5ae67...; os ganchos mudam o codigo gerado). Versao
  0.1.4-alpha.

## 2026-12-17 — A323: o crash na sequencia do medo do Kratos (issue #4) era o job do tecido depois do objeto destruido

- Issue #4: o jogador mandou o log, o crash.txt, o AUTOSAVE ("The Labyrinth", Espartano) e um video. Com o save dele o
  crash se repete aqui: o Kratos anda ate a Pandora caida ao lado do braseiro e, na fala "Kratos, nas trevas a chama da
  esperanca nos libertara", o jogo fecha com erro. Mesma assinatura do crash.txt dele (v0.1.3-alpha): escrita no
  endereco 0x114 dentro de f_0x1e40a0 (simulacao do tecido), chamada pelo job f_0x2c46b0. O crash.txt dele tem tambem
  crashes no alocador (f_0x18dc60, chamado de f_0x17f4c0) com floats no lugar de ponteiros (0x7fc000007fc00000, dois
  NaN); aqui eles aparecem tambem, as vezes ja ao carregar o save.
- Causa: o componente de tecido (SCR_cloth, tabela em 0x466240) dispara a cada quadro, sem esperar, um job do grupo
  "Anim" (f_0x2c46b0; contador do grupo em 0x4661fc, anel de 64 entradas em 0x465df8) que simula o tecido e escreve as
  juntas nas matrizes do modelo. A thread do jogo so espera o grupo em 0x1ea80b, mais tarde no quadro. Destruir um
  objeto (f_0x17fb60), o tecido dele (f_0x148ca0, que libera o tecido e a simulacao) ou reiniciar um tecido
  (f_0x148c90) nao espera. No PS4 o job comeca microssegundos depois de disparado; aqui as threads de trabalho dividem
  tres nucleos e o job espera na fila de 100 a 430 us em media, ate ~1,5 ms. Uma build de teste registrou um tecido
  destruido 160 us depois de o job dele ser disparado, com o job ainda na fila, e o crash do alocador logo depois. O
  job le o tecido ja liberado e escreve as matrizes onde aquela memoria agora aponta: no endereco 0x114 (o crash da
  Pandora) ou, com o ponteiro ainda mapeado, floats por cima dos ponteiros do heap (o crash do alocador).
- Correcao (switch/source/anim_espera.c e 3 ganchos em scripts/game_hooks.py): nos tres pontos o grupo "Anim" e
  esperado antes, como o proprio jogo faz em 0x1ea80b (gira ate o contador zerar, cedendo o nucleo como f_0x1a5e30).
  Sem job pendente e uma leitura. So o tecido usa esse grupo (o contador so e lido em 0x148810, 0x148c07 e 0x148e88).
  Cada espera com job pendente vai ao log, ate 20 linhas ("[ANIM] N job(s) de tecido pendente(s) ao destruir um
  objeto: esperou X us").
- Teste no console com o save do jogador. Sem a correcao, as 3 rodadas cairam: uma na Pandora e duas ao carregar. Com
  a correcao, o save carrega e o jogo passa pela cena das lembrancas (o pai, a mulher e a filha) e pela Pandora: o
  espirito dela acende o braseiro, o Kratos pega a lanterna e segue. Na Pandora o log mostra "3 job(s) de tecido
  pendente(s) ao destruir um objeto: esperou 5546 us", logo antes de o jogo carregar R_I_Light (a luz da Pandora): o
  ponto exato do crash. As outras esperas foram de 11 a 30 us.
- Build: A323 19b842b0 (out/builds/A323_tecido_espera_19b842b0, gerada do repositorio, instalada). AUTOSAVE do
  usuario devolvido do backup e conferido.
- scripts/referencia.json: o "codigo" regravado com a A323 (13cff0c6...). Versao 0.1.5-alpha.

## 2026-12-17 — A324: desempenho, f_0x1fc7c0 nativa (modulo de ladrilhos)

- Base da v0.1.5 (save "Cidade de Olimpia", luta na borda da praca, limite de 30 fps): 26,8 fps; quadro ~37 ms com a
  main rodando ~30 ms, pronta sem host ~5 ms e bloqueada ~1,4 ms; thread de GPU ~33 ms no envio (draws ~31 ms por
  quadro, ~2150 draws); nucleos 0-2 em 87-95%. Nas threads do jogo: f_0x1fc7c0 3,1% e f_0x1fcf30 2,9% (workers),
  snd_stream_reader_thread ~15% de um nucleo, brbDriver ~32%.
- f_0x1fc7c0 (irma da f_0x1fbbc0 da A267, chamada pela f_0x1fcf30): um objeto contra um bloco de celulas da grade
  (x0, y0, z0 e a extensao, 5 bits cada). Para cada celula com o bit ligado na mascara de visibilidade, a caixa do
  objeto cortada pela caixa da celula; se nao ficar vazia, cortada pelos limites da celula, ela alarga a caixa
  acumulada da celula. O laco traduzido anda bit a bit: ~60% do tempo nos saltos de bit desligado (desvio mal previsto).
- switch/source/native_grid.c: os bits de cada linha de uma vez (no maximo 32 em 5 bytes, os mesmos bytes que o laco
  traduzido le), so as celulas ligadas, com as mesmas operacoes de float (maxps/minps como o tradutor, sem FMA).
  Gancho na entrada (scripts/game_hooks.py) com os registradores promovidos e sem ctx: a funcao continua promovida para
  o live_calls (o chamador nao passa a sincronizar tudo) e volta pelo proprio ret. live_cmd "ngrid 0|1|2" (2: as duas,
  as celulas comparadas no ret). Teste no PC contra uma leitura literal do x86 (com NaN, +-0 e inf): 200 mil casos
  iguais.
- Console: "ngrid 2" comparou ~4,3 milhoes de chamadas, 0 divergentes. ~2000 chamadas por quadro; nativa ~0,3-0,5 us,
  traduzida ~0,6-0,7 us por chamada (o que sobra e falta de cache nas caixas). A/B na mesma sessao: 26,81 x 26,32 fps
  (+1,9%) com o limite de 30 e 29,49 x 29,12 (+1,3%) sem limite. A estatistica mede 1 chamada em 64 (por um hash do
  bloco): contadores escritos por dois nucleos a cada chamada custavam.
- Tentado e descartado: dormir mais nos lacos de espera do jogo (post_np_activity 100 us -> 1 ms, snd_stream_reader
  5 -> 10 ms) piorou o fps nas duas rodadas (30,06 x 29,53 com limite, 31,75 x 30,51 sem); tirar essas threads do host 0
  ("hosts ... 6") nao mudou nada (31,57 x 31,70).
- Thread de GPU (perfil por linha): plano, quase so falta de cache; o maior ponto proprio e a tabela das faixas ja
  enviadas no quadro (UploadShared, 1 MB, 2,9%). A instrumentacao das fases custa ~0,7%. O mixer (brbDriver) e a
  thread de streams tambem sao limitados por memoria (a primeira leitura de cada voz e de cada slot).
- Build publica 0af6887b (out/builds/A324_publico_0af6887b) testada na luta (imagem normal, sem crash, a grade nativa
  ligada). scripts/referencia.json: o "codigo" regravado (b0cd91a5...).

## 2026-12-17 — A325: memoria do jogo em paginas de 2 MB (+3,8% com a CPU no limite)

- lazy_mem mapeava cada chunk de 2 MB da memoria do jogo (as reservas sob demanda: arena, regiao proxima, pool da GPU,
  ~1,2 GB numa luta) a partir de um memalign(0x1000, 2 MB) do heap. Com o bloco do heap alinhado so a 4 KB, o kernel
  so consegue mapear o alias em paginas de 4 KB; o TLB do A57 (1024 entradas) cobre entao 4 MB, e cada falta de TLB
  custa uma leitura da tabela de paginas (muitas vezes fora do cache).
- Medida no console (switch/source/tlb_teste.c, na partida quando existe sdmc:/switch/gow3/tlb_teste; 64 MB, ponteiro
  seguido em ordem aleatoria): linhas ao acaso 170 ns por acesso com os blocos de hoje, 138 ns com blocos alinhados a
  2 MB; uma linha por pagina de 4 KB (os dados cabem no L2) 61 ns contra 16 ns (37 contra 12 em 16 MB). O heap lido
  direto da a mesma coisa que os blocos alinhados: o heap ja esta em blocos grandes, e o alias herda isso quando o
  bloco comeca alinhado.
- Correcao (lazy_mem.c, src_alloc/src_free): os chunks saem de superblocos de 32 MB alinhados a 2 MB (memalign(2 MB,
  32 MB): no maximo um buraco de 2 MB por superbloco, devolvido ao heap pelo proprio memalign; um a um, cada chunk
  deixaria um buraco de ~2 MB por causa do cabecalho do malloc). Sem espaco para um superbloco: um chunk alinhado
  avulso, depois o caminho antigo. Um superbloco todo devolvido (lazy_mem_give_back) volta ao heap.
  sdmc:/switch/gow3/mem_blocos_4k volta ao caminho antigo. Relatorio "[MEM] blocos do heap atras dos chunks".
- Console, save "Cidade de Olimpia" parado na caverna, sem limite de fps, bloom e profundidade de campo desligados
  (a main limita: 19,4 ms rodando num quadro de 20,6; quase sem espera), ABBA em sessoes separadas: 4 KB 48,54 e
  47,98 fps (mediana 48,9 nas duas), 2 MB 50,41 e 50,39 (mediana 50,8 e 50,7): +3,8%. Main rodando 19,37/19,40 ms ->
  18,73/18,73 ms por quadro. Com bloom e DoF (a GPU limita a ~43 fps) o fps nao muda, mas a main cai de 19,77/19,49
  para 18,91/18,61 ms. A luta automatica varia demais entre sessoes (26,7 a 32,8 fps sem limite) para medir isso;
  o A/B na mesma sessao nao da (o mapeamento e feito quando o chunk e tocado).
- Efeitos colaterais: blocos de memoria do kernel no processo 2094 -> 1540 (heap 1398 -> 844; a A276d desconfiava do
  slab de blocos do kernel), heap livre 1091 -> 1084 MB, 6 MB livres nos superblocos. Build publica beb5c00a
  (out/builds/A325_publico_beb5c00a) testada: 50,71 fps na mesma caverna, sem crash.
- Levantamento de nativos pelo perfil da v0.1.5 (luta): nas threads do jogo a main e plana (61 funcoes traduzidas
  fazem metade das amostras dela). Candidatas: a familia do culling (f_0x204e00, f_0x2050d0, f_0x205ac0, f_0x20e130,
  f_0x20e910: esferas contra os planos dos frustos, mascaras de bits; ~5% das amostras do jogo, na main e no worker),
  f_0x1fcf30 (o laco da grade), f_0x1a6e70, f_0x1a63e0, f_0x2d6300 (worker). A IntroLoaderThread passa a luta num
  laco esperando o contador de flips (0x185510 -> f_0x1a1500), ~5% de um nucleo.
- Ainda na memoria: o codigo do NRO tambem fica em paginas de 4 KB (o hbloader mapeia o .text a partir de um ponto
  do heap alinhado a 4 KB); agrupar o codigo quente (PGO) e o caminho mais simples. O relogio da memoria ja esta no
  maximo de fabrica (1600 MHz).

## 2026-12-17 — A326: culling por modelo nativo (f_0x204e00, f_0x2050d0 + f_0x205ac0)

- O que fazem: a f_0x2053a0 chama as duas uma vez por modelo com esqueleto (na main e no worker). A f_0x204e00 monta
  as esferas dos ossos: a posicao transformada pela matriz do osso, o raio escalado pelo maior comprimento de linha
  da matriz (rsqrtps + um passo de Newton), e por grupo a esfera em volta dos ossos. A f_0x2050d0 testa as esferas
  contra os seis planos do volume do modelo e, pela f_0x205ac0, contra os frustos globais (contador em 0x1a7f980,
  0x60 bytes cada a partir de 0x1a7fa00, cinco planos); grava uma mascara de bits por esfera e outra por par de
  esferas que se tocam. As tres somavam ~3,4% das amostras das threads do jogo no perfil da v0.1.5.
- switch/source/native_cull.c: as mesmas operacoes de ponto flutuante na mesma ordem do x86 (sem FMA; o rsqrtps pelo
  xv_rsqrt4 do tradutor; maxps/minps com os operandos como o x86 escolhe), quatro pistas por vez onde o x86 repete uma
  cadeia escalar (os tres comprimentos de linha de um osso num vetor so, o raio do grupo quatro ossos por vez, quatro
  esferas contra os planos, quatro esferas B por esfera A). As saidas antecipadas dos testes de plano so acontecem
  quando as quatro pistas estao decididas (os planos nao tem efeito colateral). As matrizes dos ossos sao buscadas
  antes do laco (prefetch: -1 us por chamada).
- Ganchos (scripts/game_hooks.py): na entrada de cada funcao, a versao nativa e o "goto" do ret da propria funcao
  (L_0x2050c8 / L_0x205386, com o rsp ainda no endereco de volta); no ret, a comparacao do modo 2. Comando ao vivo
  "ncull 0|1|2" (0 traduzidas, 1 nativas, o padrao; 2 as duas, a nativa num buffer a parte, comparadas no ret: bytes
  das mascaras e floats das esferas, dois NaN contando como iguais).
- Teste fora do console: uma transcricao literal do x86 (instrucao por instrucao) contra o native_cull.c, 600000
  casos aleatorios com NaN, +-0, infinitos e denormais: 0 diferencas, nos bits. O "ncull 2" tambem achou uma
  diferenca plantada de proposito.
- Console, save "Cidade de Olimpia": "ncull 2" com 0 divergencias em ~490 mil chamadas de cada funcao (caverna e
  luta). Por chamada: f_0x204e00 5,1-5,6 us nativa contra 7,3-7,9 traduzida; f_0x2050d0 4,8-9,1 contra 13,6-23,3.
  A/B na mesma sessao, alternando "ncull 0" e "ncull 1" a cada 40 s, parado na caverna sem limite de fps, bloom e
  profundidade de campo desligados (a main limita): 50,67 -> 51,28 fps (+1,2%, 3 rodadas) e 50,48 -> 51,46 (+1,9%,
  4 rodadas; o nativo acima em todas). Na luta automatica: 27,98 -> 28,59 e 27,85 -> 28,45 (+2,2% nas duas).
  Sem crash. A primeira versao (escalar, uma esfera/osso por vez) dava o mesmo na caverna: o tempo da f_0x2050d0
  com muitos frustos (26 em parte da luta) e o dos comprimentos dos ossos caiu com a vetorial.
- Falta da familia: o laco de esferas da f_0x20e910 (0x20f4a0..0x20f518; da para trocar so o laco) e a f_0x20e130
  (o tempo dela e espera de memoria, ponteiros encadeados: pouco a ganhar). scripts/referencia.json: o "codigo"
  regravado (773cfb86...).

## 2026-12-17 — A327: a lista de entradas da f_0x20e910 nativa (f_0x2e2690 + o laco 0x20f4a0)

- A f_0x20e910 (por modelo, chamada em 0x1bfcee) percorre duas vezes um vetor de entradas de 0x50 bytes (luzes ou
  efeitos; 242 por chamada na luta de Olimpia): a f_0x2e2690 conta as que tocam a esfera do modelo (no maximo r8d,
  50 aqui), depois o laco em 0x20f4a0 junta os ponteiros delas (no maximo 50; a 51a vai para 0x20fc12). Uma entrada
  conta quando a esfera dela (em +0) toca a do modelo (nao (s.w + e.w)^2 < |e - s|^2, a soma y + (z + x)), o bit 24
  do dword em +0x30 e igual a (flags & 4) != 0 e o dword em +0x34 tem um bit da mascara (a f_0x2e2690 tem mais dois
  testes de flag, conforme edi). As duas somavam ~1,5% das amostras do jogo, paradas nas leituras de +0x30/+0x34.
- switch/source/native_cull.c: um laco enxuto com as entradas buscadas 6 a frente (prefetch das duas linhas). A
  f_0x2e2690 inteira (gancho na entrada, "goto" do ret, como na A326). O laco da f_0x20e910: gancho em 0x20f48a
  (todo endereco do guest tem rotulo no codigo traduzido) que faz as entradas [0, n - 1) e entra no laco traduzido
  na ultima iteracao, com rsi, edi, r12d, eax e edx como o laco os tem ali: a ultima iteracao deixa rbx e
  xmm0-2 como o x86 deixa. Mais de 50 na lista: o laco traduzido refaz tudo (os mesmos ponteiros gravados de novo).
  O xmm1 que a f_0x2e2690 traduzida devolve nao e lido pelo chamador antes de ser escrito.
- Comando ao vivo "nlista 0|1|2" (0 traduzidos, 1 nativos, o padrao; 2 os dois, comparados no ret da f_0x2e2690 e
  em 0x20f51c, a saida do laco).
- Fora do console: transcricao literal do x86 (as tres variantes da f_0x2e2690 e o laco, do jeito que o gancho
  roda: n - 1 nativas + a ultima pela referencia, contra a referencia inteira, comparando r12, rax, rbx, rsi, edi
  e a lista; listas de mais de 50 incluidas), ~600000 casos: 0 diferencas; as duas diferencas plantadas no modo 2
  foram achadas.
- Console, save "Cidade de Olimpia": "nlista 2" com 0 divergencias em ~300 mil chamadas de cada uma. Por chamada,
  2,8 us nativa contra ~4,5 traduzida, cada uma. Caverna com a main no limite, A/B na mesma sessao a cada 40 s:
  51,37 -> 51,85 fps (+0,9%, o nativo acima nas 4 rodadas); numa segunda sessao (ordem invertida) 51,49 -> 51,43 na
  media, com uma janela de 47,9 (um engasgo) no lado nativo: sem ela 51,70 (+0,4%), mediana 51,4 -> 51,8. Na luta
  28,76 -> 28,33, dentro do ruido dela (janelas de 26,2 a 30,2 fps na mesma sessao). Ganho pequeno, mas o trabalho
  por chamada cai ~35% e os resultados sao os mesmos. Sem crash. scripts/referencia.json: o "codigo" regravado
  (e4e97c8a...).

## 2026-12-17 — A328: os imports sem a trava por um caminho rapido no despacho

- Na luta de Olimpia os imports que rodam sem a trava do HLE passam de 1 milhao de chamadas por segundo: _FSin
  (~290 mil/s), memset (~200 mil/s), memcpy (~140 mil/s), os mutexes do kernel (~70 mil/s cada), tres funcoes do
  Gnm (40-60 mil/s), strlen, strcmp, acosf, sceKernelReadTsc. Cada chamada passava pelo caminho lento do despacho:
  hle_import_is_pure e hle_lookup (hle.c), hle_pc_call (pcrt_bridge.c), os testes de faixa, a cadeia de testes
  "import_idx == N" (o memset e o 30o) e a lista de libc "quieta" no fim. No perfil: ~2,4% das amostras do main,
  ~3% dos workers, ~12% da thread de leitura de som.
- switch/source/x64ctx.c: cada import e classificado na primeira chamada com os testes do caminho lento, na mesma
  ordem (redirecionado, puro, devolucao de memoria, funcao HLE, runtime de PC, a cadeia). Os rapidos ficam numa
  tabela de ponteiros de funcao (uma carga por chamada; uma thread nunca ve meia classificacao) e fazem so o que o
  caminho lento faria: o historico de RVAs, a contagem amostrada, o tique de preempcao, a funcao e o retorno. Os
  ramos da cadeia de memcpy, memmove, memset, strlen, strcmp, strncmp, acosf, asinf, atanf, expf, atan2f e dos dois
  do TSC foram copiados como estao.
- Comando ao vivo "impfast 0|1" (1, o padrao; 0 tudo pelo caminho lento).
- Console, save "Cidade de Olimpia", A/B na mesma sessao: caverna 51,74 -> 52,01 fps (+0,5%, 4 de 5 rodadas); luta
  (o A/B do proprio jogo, alternando no mesmo trecho) 27,44 -> 28,90 (+5,3%). Sem crash. A segunda leva de ramos
  (de strlen em diante) rodou ~20 min na caverna sem problema.
- Nota: o contador de imports do watchdog e amostrado pelo indice do historico de RVAs (1 em 8): numa thread presa
  num laco curto e periodico ele pode pegar sempre, ou nunca, o mesmo import. Para taxas exatas, a conta da trava.

## 2026-12-17 — A329: a f_0x1c4690 nativa (marca as entradas que tocam cada esfera)

- A f_0x1c4860 (main) chama a f_0x1c4690 uma vez por esfera. Ela percorre o mesmo tipo de entrada de 0x50 bytes da
  A327 (242 por chamada na luta) e marca, num vetor de bytes, as ainda nao marcadas que passam nos testes de flag
  (bit 24 de +0x30 igual a (flags & 4) != 0, a mascara em +0x34; nenhum teste quando o dword em +0x30 e 0xffff) e
  tocam a esfera (|e - s|^2 <= (e.w + s.w)^2, a soma y + (z + x): aqui um NaN nao toca), juntando os ponteiros numa
  lista (no maximo r8d, 0x200). O unico chamador passa as flags (u32[obj+0xcc] >> 16 & 4) | 0x18. ~1,8% das
  amostras do main.
- switch/source/native_cull.c (mark_run): o laco enxuto da A327, com as entradas buscadas a frente. Gancho na entrada
  e "goto" do ret, como na A326 (scripts/game_hooks.py). O xmm1 que a versao traduzida devolve nao e lido pelo
  chamador antes de ser escrito.
- Comando ao vivo "nmarca 0|1|2" (0 traduzida, 1 nativa, o padrao; 2 as duas, comparadas no ret: o vetor de
  marcas, a lista e o eax).
- Fora do console: transcricao literal do x86, 400000 casos (raios NaN, listas cheias, entradas ja marcadas, 0xffff,
  as duas variantes de flags): 0 diferencas; a diferenca plantada no modo 2 foi achada.
- Console, save "Cidade de Olimpia": "nmarca 2" com 0 divergencias em ~123 mil chamadas. Por chamada, 2,96 us nativa
  contra 4,04 traduzida. Caverna com a main no limite, A/B a cada 40 s: 51,83 -> 52,35 fps (+1,0%, 4 de 5 rodadas).
  Na luta o A/B do jogo deu 28,76 -> 27,97, dentro do ruido dela (a mudanca so tira trabalho do main). Sem crash.
  scripts/referencia.json: o "codigo" regravado (15e3f792...).

## 2026-12-19 — A330/A331: o host ocioso acordado sem segurar a trava do HLE

- Um host sem thread para rodar esperava numa condvar presa a trava do HLE (s_lock). No Horizon, sinalizar uma condvar
  faz o kernel entregar o mutex a thread acordada (no unlock de quem sinalizou) antes de ela voltar a rodar: a trava
  fica com um host que ainda esta acordando, e o host 1 ainda espera o nucleo 1 atras da thread de GPU (0x2B contra
  0x2C dos hosts). O main, que sinaliza os semaforos dos jobs, esperava essa volta inteira na hle_lock seguinte.
- Como se achou: o post_np_activity do jogo dorme usleep(100) num laco (~3500 vezes por segundo). Um teste que alongou
  esse sono para 2 ms custou 6% na caverna, e o [ETAPAS] mostrou o main rodando o mesmo tempo (18,1 contra 18,4 ms por
  quadro) e esperando mais na trava (1,7 contra 0,5 ms por quadro, quase tudo nos sinais de semaforo do sistema de
  jobs). Com os sonos curtos os hosts acordavam quase sempre pelo prazo, e o timeout pega a trava com o host ja rodando.
- A330: cada host espera na sua condvar; a thread que fica pronta acorda um host ocioso que pode roda-la (o fixo dela;
  senao o de numero maior, o 0 por ultimo), e um host que troca de thread com a anterior ainda pronta acorda outro para
  ela. Sozinha nao mudou nada: a espera continuava numa condvar.
- A331 (switch/source/hle_thread.c): o host ocioso espera numa palavra propria (svcWaitForAddress) com a trava solta e
  so a pega quando ja roda. Com o sono de 2 ms: 52,90 fps contra 49,15 com a condvar (todas as janelas).
- Comandos ao vivo "hkick 0|1|2" (2, o padrao; 1 a A330; 0 o jeito antigo) e "tspin <us>" (giro numa trava disputada
  antes de dormir no kernel; 0, o padrao).
- Console, save "Cidade de Olimpia", A/B na mesma sessao: caverna com a main no limite 52,15 -> 52,89 fps (+1,4%, as 4
  rodadas; espera do main na trava 0,5 -> 0,3 ms por quadro); luta (o A/B do jogo) 28,51 -> 29,64 (+4,0%; o main
  "pronto sem host" 6,0 -> 5,3 ms por quadro) numa sessao e 28,87 -> 28,98 (+0,4%) noutra, com a build publica. Sem
  crash. "tspin 5": +0,8% com o modo antigo; com o 2, 52,77 -> 53,33 sem uma janela de solavanco (+1,0%, as 4
  rodadas; medianas 52,9 -> 53,3). Fica desligado por padrao ate um teste na luta.

## 2026-12-19 — A332: opcao de vibracao (issue #6)

- O jogo nao tem opcao de vibracao nos menus dele (Opcoes > Controles e Configuracoes de jogo, conferido no console).
  O menu do port (+ e - juntos) ganhou "Vibracao" na aba Jogo: desligada, os pedidos do jogo (scePadSetVibration) sao
  ignorados e um tremor em andamento para na hora (hle_pad.c). Chave vibration no gow3_nx.ini (1, o padrao).
- Console: o item aparece, troca para Desligado e grava vibration=0 no .ini.

## 2026-12-19 — A333: WAD que nao le ate o fim (issue #5)

- Issue #5 (crash ao entrar no predio das Cavernas, "em todas as versoes no mesmo ponto"): o log mostra, logo antes do
  crash, "ERRO no WAD compactado .../CAV200.WAD: 327680 de 395168 bytes em 164102144 (errno 5)". O jogo abre o
  CAV200.WAD ao entrar no predio e o le do inicio ao fim; so o ultimo pedaco falhou (o arquivo do jogador no cartao esta
  danificado ou incompleto no fim). O jogo recebeu a leitura curta, montou a fase com parte do arquivo e caiu logo
  depois (enderecos sem sentido; o "0xd401" do crash.txt e consequencia). No console daqui, com o save do jogador, a
  mesma leitura vem inteira e o Kratos entra no predio sem problema. O CAV200.WAD gerado aqui tem 113.268.715 bytes no
  cartao (compactado).
- switch/source/hle_file.c: uma leitura de WAD que falha antes do fim do arquivo e tentada de novo (3 vezes, 100 ms de
  intervalo: um erro do cartao pode passar). Se continuar falhando, a leitura nao volta: o jogo fica no simbolo de
  carregamento com um aviso na tela que diz qual arquivo copiar de novo, em vez de cair. Vale para os WADs compactados e
  para os comuns (depois da leitura por buffer). sdmc:/switch/gow3/simular_wad_danificado com o nome de um WAD faz as
  leituras dele falharem da metade em diante, para teste (nada muda no cartao).
- Console: com BAS200.WAD simulado, o save "Cidade de Olimpia" mostra "Arquivo do jogo danificado" com o caminho do
  arquivo e o simbolo de carregamento seguindo, sem crash.

## 2026-12-19 — A334: embaralhamentos de dois registros como duas permutacoes

- O shuffles.py (A278) escreve shufps/unpck*/movlhps/movhlps como __builtin_shuffle(a, b, mascara). O GCC faz numa
  instrucao as mascaras que uma permutacao do AArch64 cobre e o resto com um TBL sobre o par {a, b}: carrega a
  constante de indices, copia a e b para dois registros seguidos e, em um terco dos casos, monta o par pela pilha. No
  Cortex-A57 uma permutacao tem latencia 3 e o TBL de dois registros 6 (mais as copias).
- scripts/perm_neon.py (passada nova, depois da pshufb_tbl): cada mascara que o jogo usa vira duas permutacoes (zip,
  uzp, trn, ext, ins, dup, rev64), achadas por busca e conferidas contra a mascara; um asm vazio entre as duas impede
  o GCC de junta-las de novo num TBL. 2045 embaralhamentos em 13 mascaras. No NRO, os TBL de dois registros caem de
  2461 para 608 e os montados pela pilha de 854 para 108.
- Console, caverna, ABBA entre aberturas: 52,93 -> 53,16 fps (+0,4%), sem crash.

## 2026-12-19 — A335: o laco das luzes da f_0x1fcf30 nativo

- A f_0x1fcf30 (worker, ~2% das threads do jogo na luta) passa as luzes de uma lista contra a grade de ladrilhos no
  laco 0x1fdc60: pula as luzes com o bit apagado e testa a esfera de cada uma, levada pela matriz da grade, contra a
  caixa dela. ~230 das 533 amostras da funcao eram esse teste.
- switch/source/native_cull.c (gow3_luzes): o mesmo laco em NEON, na ordem das operacoes do x86, ate a primeira luz
  que passa; o codigo traduzido segue dali com os registros exatos. Comando ao vivo "nluz 0|1|2" (0 o traduzido, 1 o
  nativo, o padrao; 2 roda os dois e compara).
- Console, save "Cidade de Olimpia": com "nluz 2", 69.235.855 luzes comparadas e 0 divergentes. Na mesma sessao,
  caverna 52,67 -> 52,93 fps (+0,5%, 12 janelas de cada), luta 29,30 -> 29,28 (igual). Sem crash.

## 2026-12-19 — A336: o spill de um registro vetorial sem zerar a metade de cima

- Nas funcoes com os registros vetoriais em variaveis locais, cada chamada e cada saida grava no contexto os
  registros que a funcao mudou (xv_ctx_st, switch/include/x64simd.h), e a gravacao zerava tambem os 128 bits de cima
  (dois stp xzr). Eram 645 das 3734 amostras das sequencias de chamada.
- So as funcoes que nao tocam os bits de cima ficam com os registros em locais (promote_regs.py); as que usam AVX-256
  trabalham no contexto e escrevem o registro inteiro antes de ler a metade de cima. Conferido no codigo gerado: das
  452 operacoes de 256 bits, nenhuma le a metade de cima de um registro sem uma escrita antes na mesma funcao e sem
  chamada no meio (a unica que a ordem do texto acusou, 0x8dcf6 na f_0x8d500, recebe o ymm0 inteiro de um
  vinsertf128 em 0x8db2a, sem chamada no caminho). O codigo do host nao le a metade de cima.
- Console, caverna, ABBA entre aberturas: 53,18 (sem uma janela de solavanco) e 53,64 -> 53,84 e 53,99 fps (+0,5 a
  +1,0%), sem crash.

## 2026-12-19 — A337: as chamadas sem o rip e com um contador so

- Cada chamada direta gravava ctx->rip (so impresso, e com uma RVA onde quem le espera um endereco), o alvo no
  historico rva_hist pelo indice rva_idx (carga e gravacao) e o contador de preempcao (outra carga e gravacao). Eram
  ~730 das 2087 amostras das sequencias de chamada. Cada retorno lia o endereco de volta da pilha so para grava-lo em
  ctx->rip.
- switch/include/x64ctx.h: X64_CALL_DIRECT sem o rip e com um contador so (preempt_tick) para o historico e a
  preempcao; o rva_idx saiu. As folhas copiadas no lugar da chamada (inline_leaves) contam no leaf_tick, com a
  x64_preempt_leaf: o historico fica so com chamadas de verdade e o numero de checagens de preempcao e o mesmo de antes.
  switch/source/x64ctx.c: o despachante e os imports no mesmo contador.
- scripts/ret_rip.py (passada nova, a ultima): 9069 retornos sem a gravacao do ctx->rip. O ctx->rip fica com o alvo
  ou o retorno do despachante; o relatorio de crash segue com os 32 ultimos alvos do rva_hist.
- Com a A336, o codigo do jogo caiu de 2.563.341 para 2.309.309 instrucoes (-10%).
- Console, caverna, ABBA entre aberturas: 53,95 e 53,84 -> 54,71 e 54,61 fps (+1,4%), sem crash.

## 2026-12-19 — A338: os imports puros mais chamados direto dos registros

- Uma chamada a um import passa pela entrada dele na PLT: o codigo traduzido grava no contexto todo registro que a
  funcao escreveu (o despachante pode ler qualquer um), chama o x64_dispatch, que acha o tratador do import e o roda
  sobre o contexto, e recarrega todo registro ainda vivo. _FSin (o sinf/cosf da libc), memset e memcpy sao ~600 mil
  chamadas por segundo em Olimpia (a contagem de imports do watchdog); uma chamada ao _FSin gravava 6 registros gerais
  e 6 vetoriais e recarregava 5.
- scripts/import_calls.py (passada nova, a ultima): cada chamada de uma funcao promovida a _FSin, memcpy, memset,
  strlen, expf, atanf, memmove, acosf, atan2f ou asinf (1189 pontos) vira "se g_imp_direct[i], o trabalho do import
  sobre as variaveis locais; senao, o caminho original". O ramo direto le os argumentos da variavel local quando o
  original a gravava nessa chamada (do contexto quando nao), poe os resultados (rax, xmm0) onde o original os
  recarregaria, larga as gravacoes e recargas que o import nao muda e mantem as recargas sem gravacao (flags,
  xmm8-15), que leem o contexto que o import nao toca.
- switch/source/x64ctx.c e hle_libc.c: as funcoes diretas (x64_imp_*) fazem o trabalho dos tratadores, que passam a
  chama-las. g_imp_direct[i] so vira 1 quando o despachante classifica o import i (na primeira chamada) como o
  tratador que o ramo direto substitui, e enquanto o "impfast" esta ligado; senao, o ponto de chamada segue pelo
  caminho original. Nao fazem o que o despacho fazia a mais: a entrada no rva_hist, a contagem amostrada (a lista do
  watchdog deixa de mostrar esses imports) e o tique de preempcao.
- Console, caverna, ABBA entre aberturas: 54,79 e 54,65 -> 55,55 e 55,54 fps (+1,5%, sem as janelas de solavanco; as
  medianas 54,8 e 54,7 -> 55,6 e 55,5), a etapa principal do quadro do main 6,26 -> 5,79 ms. A lista do watchdog
  confirma: _FSin, memset e memcpy sairam dela. Sem crash.

## 2026-12-19 — A342/A343: menos trabalho por draw na thread de GPU (a luta)

- O jogo roda travado a 30 FPS; o que se ve abaixo disso sao as lutas. Na de Olimpia (save 5/17, bench_luta) o quadro
  tem ~34 ms: a thread de GPU grava ~2070 draws em ~33 ms (esperando o jogo 0,1 ms), a GPU leva ~31 ms e o main roda
  ~25 ms. Por draw, ~15 us: vertices 7,8 ms por quadro, programa 6,5 (o ProgramSpec 4,3), texturas 5,1, buffers 4,9.
  O estado repetido do draw anterior: mesmo programa 72%, mesmos dados do PS 54%, dos dois estagios 27%; o drawfast
  (os dois iguais) pegava 14%.
- A342, "psrapido" (gow3_render_dk.cpp, live_cmd "psrapido 0|1", ligado): o drawfast so para o estagio de pixel. O
  PS mantem buffers, bloco push e texturas quando o programa, o user data dele, o viewport, a escala, a epoca de
  ligacao, as geracoes do cache de texturas e o numero de alvos sao os do ultimo draw que o ligou, essa ligacao foi
  pura (sem alvo, imagem de compute ou textura ainda nao carregada: o que a memoria de texturas chama de guardavel)
  e o estagio nao escreve buffer. Os mesmos dados que ja estavam ligados: o UploadShared reaproveita as copias de um
  quadro por endereco e tamanho, entao os mesmos V# davam as mesmas copias. ~470-800 draws por quadro na luta.
- A343, "progrep" (live_cmd "progrep 0|1", ligado): o programa do draw anterior quando a chave dele (enderecos dos
  estagios, rect, formatos de saida do PS) e o user data dos dois estagios sao os mesmos, na mesma epoca de ligacao e
  com as mesmas flags da especializacao: sem o FindProgram e o ProgramSpec, e com ele sem o walker de SRT dos dois
  estagios (o BindStageBuffers percorre o estagio que liga; o drawfast e o psrapido nao ligam nenhum). ~300 draws por
  quadro, inclusive os do drawfast, que pagavam a busca inteira. Programas nunca sao apagados.
- Console, luta, A/B na mesma sessao: psrapido 1/0 = 29,28 / 28,87 FPS (draws 30,7 / 31,2 ms por quadro); com ele
  ligado, progrep 1/0 = 29,52 / 28,85 (draws 30,7 / 31,4 ms). Capturas na caverna e na luta com os dois ligados e
  desligados: iguais a menos da animacao. Sem crash; as variantes criadas iguais as das sessoes de antes (45-48).
- Na caverna (o main no limite, 55 FPS sem a trava) nao muda nada, como esperado.
- Build publica com A334-A343 (2026-12-23, gerada do repositorio): save 9 parado 29,1 FPS, caverna 56,0, luta de
  Olimpia com o A/B na mesma sessao "psrapido 0;progrep 0;nluz 0" contra os tres ligados = 25,58 / 25,99 FPS (draws
  32,8 / 31,6 ms por quadro). Imagem normal nas tres, sem crash.

## 2026-12-21 — A353: chao branco no patio superior (issue #7)

- Relato (issue #7): carregando o autosave do patio superior e entrando na cena da besta, o chao fica todo branco, em
  todas as versoes. Com o save do jogador o branco aparece no console ja na vista do spawn.
- O chao molhado e um draw so (programa 184) com reflexo planar. O pixel shader le o alvo de reflexo (meia resolucao,
  RGBA8, espelhado); onde o texel e exatamente (0,0,0,1), o "nada refletido", usa o mapa de cubo do ambiente (BC3, LOD
  >= 4) multiplicado por 147,7. Uma copia do alvo de reflexo feita na hora do draw mostrou o alvo 100% (0,0,0,255): o
  chao inteiro ia para o cubo, branco.
- Causa: o primeiro draw da passada de reflexo (um retangulo, programa 3) limpa cor e profundidade num draw so, com
  DB_RENDER_CONTROL.DEPTH_CLEAR_ENABLE. O renderer limpava a profundidade para DB_DEPTH_CLEAR (1,0), mas o draw rodava
  em seguida com escrita de profundidade e funcao ALWAYS e gravava o proprio z por cima (o VS do retangulo poe z = 0).
  No GCN, com esse bit, o DB grava o valor de limpeza, nao o z do shader. Os ~250 draws refletidos (LEQUAL) falhavam
  todos. As limpezas so de profundidade nao tinham o problema (o draw e pulado), por isso o resto do jogo estava certo.
- Correcao (gow3_render_dk.cpp, ApplyState): um draw com depth_clear_enable nao escreve o proprio z; a limpeza fica.
  live_cmd "zlimpa 0|1" (padrao 1) e a linha periodica "draws de limpeza (DEPTH_CLEAR_ENABLE) sem escrever o proprio
  z: N" no log (~1 por quadro nessa area). Nao muda o hash do tradutor nem o codigo do jogo.
- Console, save do jogador: brilho medio do chao na vista do spawn 45,8 (correcao) contra 189,6 (sem); no patio da
  besta 27,7 contra 189,5. O alvo de reflexo agora tem a cena refletida (paredes, pilares, Kratos). FPS igual.

## 2026-12-23 — A356: o estado padrao da GPU (issue #9, tela branca depois dos Tres Juizes)

- Relato (issue #9): depois de quebrar a corrente nos Tres Juizes, a cutscene fica branca e so o audio toca. Os logs
  do jogador mostram que o video e o PAND911.BSF (o que vem logo depois da corrente). O primeiro draw do video (o
  programa que converte YUV em RGB) desenha num alvo novo com a mistura aditiva (SRC_ALPHA + ONE) que os ultimos
  draws do quadro anterior deixaram ligada: cada quadro do video somava ao anterior e a imagem ia ao branco em ~0,5 s
  (o primeiro quadro do video do jogador sai certo).
- Causa: sceGnmDrawInitDefaultHardwareState200, que o jogo chama no comeco de cada command buffer, so escrevia um NOP
  de 0x100 dwords. A biblioteca do PS4 escreve CONTEXT_CONTROL, CLEAR_STATE, ACQUIRE_MEM e a sequencia de
  inicializacao 2.00, que poem o estado de contexto no padrao (mistura desligada). Os outros videos herdavam uma
  mistura que nao estraga a imagem (desligada ou alfa normal) e por isso tocavam certo.
- Correcao (hle_gnm.c): a funcao escreve essas sequencias (do shadPS4: core/libraries/gnmdriver/gnmdriver.cpp e
  gnmdriver_init.h, GPL-2.0-or-later) e completa o bloco de 0x100 dwords com o NOP. O PM4 CLEAR_STATE agora poe os
  valores padrao dos registradores de contexto (video_core/amdgpu/regs.cpp do shadPS4, valores do fpPS4) em vez de
  so zerar. live_cmd "estadopadrao 0|1" (padrao 1; 0 volta ao NOP, para comparar) e a linha "[GNM] A356: estado
  padrao da GPU no comando N" no log.
- Console, com o save dos Tres Juizes do jogador: a cutscene toca normal; o primeiro draw do video sai com a mistura
  desligada ("blend 0" no trace do video), e os videos de abertura e da Pandora com Atena tambem. A funcao e chamada
  uma vez por command buffer (4096 chamadas para 3861 envios no mesmo trecho). No save do Reino de Hades a GPU fica
  em 29,5-30,0 ms por quadro, igual a antes. Nao muda o hash do tradutor nem o codigo do jogo.

## 2026-12-23 — A357: os imports que o jogo chamava sem implementacao

- Inventario dos 387 imports (os do jogo e os da libc.prx e da libSceFios2 ligadas): 35 da Fios2 rodam o codigo do
  proprio modulo, 118 sao HLE por NID, 89 sao do runtime de PC, 81 ficam na cadeia de indices do x64ctx.c e 3 devolvem
  memoria. Os sem tratador sao dados (o loader liga), imports que so a libc.prx usa (o codigo dela nao roda: o HLE
  atende a libc) e a familia sceLibcMspace*, que so a tabela de substituicao do malloc do jogo chama (o malloc do HLE
  nao passa por ela). Chamados de fato sem implementacao (as linhas "Stub chamada" de 30 logs): so getargc, getargv,
  strdup e munmap (libScePosix). As 11 funcoes da GnmDriver conferem com o shadPS4.
- hle_libc.c: getargc e getargv devolvem o argc/argv que o main.c passa ao _start (g_gow3_guest_argv; o jogo so le
  opcoes com argc >= 2). strdup copia de verdade: um inicializador estatico copia "NULL", o nome padrao de alguns
  registros, e guarda a copia como deslocamento de 32 bits a partir do campo; com o 0 do stub o nome saia vazio (no
  console a copia fica a +506 MB da imagem, dentro do alcance). munmap devolve 0: o jogo chama
  sceKernelReleaseDirectMemory logo depois para o mesmo bloco, e e ela que devolve a memoria, como no PS4. As
  sceLibcMspace* usam o heap do jogo.
- x64ctx.c: sceVideoOutSetBufferAttribute preenche o atributo (formato, tiling, aspecto, largura, altura, pitch),
  como o shadPS4; o RegisterBuffers lia restos da pilha (o log mostrava 32x14, agora 1920x1080; a apresentacao do
  deko3d nao usa esse tamanho). sceVideoOutGetResolutionStatus preenche o registro todo (taxa 59,94 Hz e tela de 50",
  como o shadPS4; o jogo grava 1920x1080 no registro dele logo depois).
- Console (save do Reino de Hades): "[HLE] 134 imports resolvidos por NID" (eram 118), nenhuma "Stub chamada",
  imagem normal, GPU igual. Nao muda o hash do tradutor nem o codigo do jogo.

## 2026-12-23 — A358: a derivada vertical dos pixel shaders (UAM)
- Achado dos ports renut-nx (patch 17 do UAM deles), conferido aqui: o st_glsl_to_tgsi.cpp do Mesa multiplica o
  operando do DDY (dFdy, e o fwidth por ele) e o y do interpolateAtOffset por STATE_FB_WPOS_Y_TRANSFORM.x (1 para um
  FBO, -1 para o buffer da janela). O deko3d nunca preenche esse estado: o UAM o poe no inicio do constbuf1 do proprio
  modulo como 0.0, e o codigo le c[1][0x0] (FMUL antes do DDY). Toda derivada vertical saia 0.
- Aqui so os pixel shaders com a leitura de quad emulada usam dFdy (emit_spirv_warp.cpp: QuadRead soma
  dy * dFdyFine(linha) para ler a outra linha do quad; vem do DS_SWIZZLE e do S_WQM com mascara). Com o fator 0 a
  linha de baixo lia a propria linha: derivadas manuais verticais 0 e a mascara do WQM sem os vizinhos de cima e de
  baixo. O deko3d desenha com a origem em cima e sem inversao, o caso de um FBO no Mesa (fator +1): o DDY do
  hardware como esta, a linha de baixo menos a de cima.
- third_party/uam/mesa-imported/state_tracker/st_glsl_to_tgsi.cpp: sem a multiplicacao nos dois lugares. No PC, de
  267 shaders de teste que compilam, os 8 com dFdy mudaram e os 259 outros sairam byte a byte iguais.
- gow3_render_dk.cpp: SourceHash ganha DerivRevision (bit 40) so para fonte com dFdy, fwidth ou interpolateAtOffset;
  o resto do pacote de modulos e do [Y] continua valendo. Um registro do cache de traducao nomeia os modulos pelo
  hash gravado, sem a fonte: LoadModule recusa um modulo de fragmento cujo constbuf1 comeca com 0 e que tem FMUL de
  c[1][0x0] (StaleDerivModule; os 8 velhos tem de 2 a 4 dessas, nenhum dos 259 outros le c[1]), e o programa e
  traduzido de novo com o modulo refeito sob o hash novo ("[deko3d] A358: modulo ... feito de novo" no log). O hash
  do tradutor nao muda.
- Console (save do Reino de Hades): 4 modulos antigos refeitos, GPU igual (29,8-30,2 ms/quadro), imagem normal.

## 2026-12-23 — A359: as vozes de musica que o emissor deixava tocando
- Do GOW3rehooked (0f352fd, as issues #154 e #161 deles: duas musicas ao mesmo tempo, a velha sob a nova, na Tumba de
  Ares e em outros lugares). Um emissor de som guarda as entradas numa lista circular em +0x98: o handle da voz em
  +0x10 e a definicao do som em +0x18 (zerada = parada pedida); o bit 0 do byte +0x3d da definicao marca um som que
  repete (musica, loops).
- A troca de musica do script (f_0x1028a0) zera a entrada antiga; a proxima atualizacao do emissor (f_0x1d8230, o job
  de som) para a voz. Mas essa atualizacao retorna logo enquanto a parte dona do emissor esta inativa (f_0x17a4e0):
  uma troca feita nessa janela deixava a musica velha tocando junto com a nova. E destruir um emissor (f_0x1dbff0 por
  f_0x1d7620) libera as entradas sem parar as vozes: uma voz que repete fica sem dono para para-la.
- switch/source/som_emissor.c, dois ganchos em scripts/game_hooks.py: na entrada de f_0x1d8230, com a parte inativa,
  as vozes com parada pedida sao paradas (modo 0, como a atualizacao faria); na entrada de f_0x1dbff0, as pedidas e
  as que repetem (modo 1); os sons de uma vez tocam ate o fim, como antes. A parada e a do jogo (f_0x245dc0), na mesma
  thread e no mesmo ponto; os registradores do contexto sao salvos e restaurados em volta. live_cmd "emissor 0|1";
  as primeiras paradas de cada tipo vao para o log ("[SOM] A359"). E o outro caminho do sintoma da A322
  (som_contador.c, a leitura do contador de instancias).
- Console (save da Cidade de Olimpia ate a luta do Helios): sem erro, nenhuma voz parada nesse trecho (o caso e raro).

## 2026-12-23 — A344/A348/A349: os pixel shaders na ordem em que usam os valores

- Onde a GPU e o limite (o Reino de Hades, a luta com a Gaia) o desfoque da profundidade de campo custava ~4,5 ms por
  quadro: 226 registradores (25 leituras de textura, cada uma decodificada de sRGB). O UAM aloca registradores na ordem
  do GLSL, e a traducao escreve um estagio como o original: todas as leituras e a aritmetica delas primeiro, as somas
  no fim, entao cada valor vive ate o fim.
- A344 (`switch/gpulib/shim/gow3_psorder.h`, SinkDeclarations): cada temporario de atribuicao unica do nivel de cima
  do main() desce ate logo antes do primeiro uso; qualquer outra linha (atribuicao, bloco, desvio) e uma parede que
  nada atravessa. O desfoque 226 -> 103 registradores; os passes de tela cheia 10-37% mais rapidos.
- A348 (Gow3PsOrder::ScheduleReads, so em estagios com 12 ou mais leituras, os filtros): as leituras e os valores
  feitos delas na ordem em que as somas os pegam, 4 leituras em voo; as coordenadas repetidas do filtro em linhas
  proprias (compartilhadas) e temporarios repetidos com o nome do primeiro. O desfoque 103 -> 29 registradores,
  2,5 -> 1,2 ms por quadro.
- Nenhum dos dois e igual bit a bit: o backend do UAM so funde uma multiplicacao na soma seguinte dentro de um bloco,
  e quais pares viram fma muda (o ultimo bit dessas somas). Imagem igual a olho.
- A349: as duas por padrao (`sdmc:/switch/gow3/dk_ps_sink`, quando comeca com um numero, escolhe outro modo: 0
  desligadas, 1 so a A344, 9 o padrao; cada modo fora do padrao com o proprio cache de traducao,
  `tcache_r2_af<N>.bin`). O `gow3_psorder.h` entrou no hash do tradutor: o cache de traducao e o pacote do [Y]
  anteriores ficam velhos, e o [Y] precisa ser feito de novo.
- Console, Reino de Hades parado: cerca de -3,5 ms de GPU por quadro comparando quadros com o mesmo numero de draws;
  ~33,7-34,2 FPS contra ~31-32 sem as duas. Nas lutas o limite e a thread de GPU, e o FPS nao muda.
- A350 (opcional, `dk_ps_sink` +16, fora do hash do tradutor): as saidas do VS que o pixel shader do programa nunca le
  viram globais (menos instrucoes e registradores no PC); no console nao deu ganho medivel, entao fica desligada.

## 2026-12-23 — A346: o laco de luzes le cada luz pelo indice do laco

- O VS rapido das luzes por objeto (A277) passa tambem por Gow3LightCull::SimplifyLoops (`gow3_lightcull.h`), nos 5
  lacos de luz:
  - o indice do vec4 da luz direto do indice do laco (E * 3u e data[indice + K / 16]) no lugar da cadeia de deslocamentos
    de bytes do SPIR-V, que o UAM refazia a cada leitura (11 instrucoes por volta);
  - o limite proprio do laco, min(contagem, 4096), calculado uma vez antes do laco, no lugar da trava compartilhada
    `++gow3_loops > 4096` em toda volta. Toda volta anda o indice, entao o laco ainda acaba em 4096 voltas.
- Codigo final da Maxwell: uma volta com a luz acesa 61 -> 47 instrucoes, uma luz fora de alcance 33 -> 21, sem subir
  registradores.
- Console: no Reino de Hades (os lacos chegam a ~24% do quadro) +4,9% de FPS; nas outras cenas o tempo desses draws cai
  ate 15%, mas o FPS nao muda (la o VS das luzes nao esta no caminho critico). Imagem igual ao VS do jogo.
- Ligada por padrao; `sdmc:/switch/gow3/dk_luz_enderecos` comecando com '0' desliga. Os VS rapidos dela tem o proprio
  arquivo de verificacoes, `luzes_verificadas_e.bin` (o `luzes_verificadas.bin` antigo deixa de ser usado).

## 2026-12-23 — A351/A352: o [Y] reaproveita os modulos e o UAM compila em varias threads

- A351 (`tools/aot/aot_main.cpp`): o [Y] le o pacote instalado (`dksh_pack.idx/.bin`) e copia o modulo do mesmo hash
  em vez de compilar de novo (o hash e o do GLSL, do estagio, da versao do UAM e do escalonador: a chave pela qual o
  jogo carrega). Depois de uma mudanca que toca so um estagio (como a A349, nos pixel shaders), o [Y] compila so o que
  mudou. `sdmc:/switch/gow3/precompilar_sem_reuso` compila tudo.
- A352: o UAM compilava um shader por vez (`g_uam_lock`): o `c11/threads.h` dele e falso (as travas do Mesa nao
  travavam nada), havia um gl_context estatico, os tipos e funcoes internas do GLSL eram liberados a cada compilacao e o
  log ia pelo stderr global. Juntas, duas compilacoes derrubavam o jogo em `glsl_type::std140_base_alignment`.
  Agora (`third_party/uam`): pthread de verdade nas travas, um contexto por compilacao, os tipos e funcoes internas
  mantidos entre compilacoes (como no proprio Mesa), o log por thread (`source/uam_log.h`), o contador `in_array` do
  st_glsl_to_tgsi por thread e as 5 funcoes do glsl_types.cpp que liam a entrada da tabela depois de destravar lendo
  antes. O `g_uam_lock` saiu.
- No PC: modulos byte a byte iguais aos de antes em serie e em 3 threads (10 rodadas, 360 shaders), ThreadSanitizer
  sem avisos (304 antes do conserto). No console: um [Y] em modo de verificacao
  (`sdmc:/switch/gow3/precompilar_verificar`, compila tudo e compara com o pacote instalado) deu 60098 modulos iguais
  e 0 diferentes. O [Y] ficou ~3x mais rapido na parte do UAM.
- As threads do [Y] escrevem stdout/stderr no `saida.txt`: o console de texto do libnx nao e thread-safe, e uma
  mensagem do tradutor numa thread do [Y] junto com a linha de progresso derrubou o [Y] num teste.

## 2026-12-23 — A355: o [Y] verifica as luzes e faz os VS rapidos

- Cada programa com o laco de luzes, na primeira vez que aparecia numa area, esperava a verificacao das luzes por
  objeto (o programa traduzido de novo, 0,1-1,4 s) e depois o UAM do VS rapido (0,2-2,7 s), na frente dos programas
  novos de verdade: travadas curtas em areas novas.
- Agora o [Y] faz, para o VS de cada programa que gera, o que o jogo faria: a verificacao e a aceitacao
  (Gow3AotLightCheck), o VS rapido pelo mesmo caminho do jogo (MakeFastVs: FastLoops + A346), compila esse VS para o
  pacote e grava o registro no arquivo de luzes das flags em uso (`luzes_verificadas_e.bin`), no formato do jogo. As
  flags de luz sao lidas por ReadLightFlags, no renderizador e no [Y]. No fim, as verificacoes que o proprio jogo ja
  tinha feito e o [Y] nao fez ficam junto; o arquivo anterior fica como `.antigo`.
- Console: 848 VS de luz verificados no [Y] do jogo inteiro (~1 min a mais); no Reino de Hades "verificacoes do SD:
  211 usadas, 0 novas", 201 programas com o VS rapido lido do SD, nenhum refeito durante o jogo. Imagem normal.
- Build publica com A344-A355 (2026-12-23, gerada do repositorio, com o pacote do [Y] ja feito no console): Reino de
  Hades parado 33,8 FPS (o VS rapido das luzes desligado/ligado ao vivo: 30,5 / 33,7), caverna 56,7, luta de Olimpia
  com psrapido e progrep desligados/ligados 27,83 / 29,06 FPS (draws 32,0 / 30,6 ms por quadro), 0 falhas de audio.
  "verificacoes do SD: N usadas, 0 novas" nas tres: nenhuma verificacao de luz feita durante o jogo. Imagem normal,
  sem crash.

## 2026-12-23 — A363-A365: menos trabalho por draw na thread de GPU

- Na luta de Olimpia o limite e a gravacao dos draws (~31 ms por quadro, para ~26 ms de trabalho real da GPU). Duas
  ideias medidas antes e descartadas: dividir a gravacao entre threads (na luta nao ha nucleo livre: uma thread
  auxiliar ou tira tempo do jogo ou fica sem CPU) e guardar a ligacao de cada draw de um quadro para o outro (nenhum
  draw repete o quadro anterior: o jogo monta as tabelas de cada draw em memoria nova a cada quadro). O perfil de CPU
  da thread de GPU e plano; o que sobra e, na maior parte, falta de cache em tabelas grandes e as copias para o anel
  de upload.
- A363 (live_cmd "cortes 0|1", ligado por padrao): a cauda zerada ate 256 bytes do Upload so para o que pode virar
  buffer uniforme (indices e vertices sao ligados no proprio tamanho; uma copia de vertices achada depois para um
  buffer uniforme ganha a cauda nessa hora); a conferencia de cada programa por quadro pelas primeiras palavras e pelo
  rodape OrbShdr (o hash do compilador) em vez de 8 palavras espalhadas pelo codigo (o hash inteiro a cada 64 quadros
  continua); os slots da tabela de uploads do quadro pedidos antes das buscas dos buffers de cada estagio; e no
  hle_gnm.c a lista de pixel shaders do quadro nao e percorrida quando o PS e o do draw anterior.
- A364 ("prefcedo 0|1", ligado): o que o draw vai buscar pedido a memoria quando a chave ja e conhecida: o slot do
  indice no inicio do draw e a entrada dele depois da fase de programa; os grupos de vertices de uma vez; no
  ProgramSpec os slots de mascara dos dois estagios antes de percorrer as tabelas (SRT) e os vetores de cada um logo
  depois. Mesmas buscas, na mesma ordem.
- A365 ("copiafundida 0|1", ligado): o Upload copia os dados e zera a cauda numa passada so, com stores alinhados de
  16 bytes (o anel e memoria nao cacheada pela CPU, de escrita combinada: o memcpy de tamanhos pequenos faz stores
  sobrepostos e o memset comecava desalinhado). A cauda continua necessaria: o deko3d arredonda o tamanho do buffer
  uniforme para 256 bytes. Conferido no PC: igual a memcpy + memset byte a byte de 0 a 1100 bytes.
- Console (A/B na mesma luta): A363 28,54 -> 29,38 FPS, A364 29,15 -> 29,28, A365 29,12 -> 29,78, 0 falhas de audio.
  Reino de Hades e caverna parados (presos na GPU): sem mudanca. Nada muda no tradutor: o [Y] continua valendo.
- Build publica (gerada do repositorio): luta de Olimpia com tudo desligado/ligado 28,31 / 29,96 FPS (draws 31,6 /
  29,6 ms por quadro), 0 falhas de audio, sem crash, imagem normal.

## 2026-12-24 — A366: as multiplicacoes legacy do GCN pelo modo FMZ da GPU (issue #10)

- Issue #10: no andar de cima da Chama Sagrada, o fogo da Caixa de Pandora fica com blocos pretos grandes alguns
  segundos depois de girar a manivela (0.1.7 e 0.1.9). Nao reproduzido aqui (a manivela nao foi acionada pelo
  controle remoto do console), mas a varredura dos shaders do jogo achou uma diferenca de semantica que produz isso.
  Os shaders do GOW3 usam as multiplicacoes "legacy" do GCN, em que 0 x qualquer coisa da 0 mesmo com infinito ou NaN:
  nos 27944 shaders dos WADs, 445 mil V_MUL_LEGACY_F32, 235 mil V_MAC_LEGACY_F32 e 172 mil V_MAD_LEGACY_F32, ao lado
  de 2,4 milhoes de multiplicacoes comuns. O tradutor so fazia a V_MUL_LEGACY (comparacao e selecao); a MAC e a MAD
  legacy viravam multiplicacao comum, e 0 x infinito dava NaN, que sai preto na tela e se espalha em blocos nos
  filtros de reducao. A fonte comum do infinito e a V_RSQ_CLAMP_F32 (normalizacoes, 120 mil), feita sem o limite:
  rsq(0) dava infinito em vez de FLT_MAX.
- A366: cada estagio traduzido leva a linha "#define GOW3_FMZ 1" (gow3_shader.cpp, ToGlsl), e o UAM, ao achar a
  linha, compila com mul_zero_wins (third_party/uam, compiler_iface.cpp): todas as multiplicacoes saem no modo FMZ da
  propria GPU (FMUL/FFMA.FMZ do Maxwell), sem custo. As multiplicacoes comuns tambem ganham o FMZ, o que so muda o
  resultado onde o proprio PS4 daria NaN. V_RSQ_CLAMP_F32 e V_RCP_CLAMP_F32 limitadas a +-FLT_MAX. A selecao da
  V_MUL_LEGACY fica, agora redundante: o reconhecimento dos lacos de luz (gow3_lightcull.h) procura esse GLSL, e sem
  ela nao ha corte de luzes nem VS rapido (Reino de Hades a 20,6 FPS numa primeira versao).
- No PC: 132 pixel shaders do jogo compilados pelo UAM com e sem FMZ, 42100 instrucoes nos dois.
- Console, Reino de Hades parado (a GPU e o limite): A366 36,3 e 33,3 FPS, a versao anterior 35,7 (33,6 e 36,1 em
  outras sessoes do mesmo dia: a cena varia com os inimigos); GPU por draw igual (~20 us na passada principal),
  0 falhas de compilacao, imagem normal. Build publica (gerada do repositorio): 38,6 FPS, 0 falhas de compilacao em
  537 programas, VS rapido em 200, imagem normal.
- O tradutor mudou (hash 0xa77371f5c07101d2): o [Y] precisa ser refeito.

## 2026-12-24 — A367: o código do NRO em blocos de 2 MB

- O hbloader lê o NRO para o início do heap dele e o mapeia (svcMapProcessCodeMemory) num endereço aleatório alinhado
  só a 4 KB. O heap é feito de blocos físicos de 2 MB, mas um mapeamento só usa um bloco desses onde o endereço virtual
  e o físico coincidem módulo 2 MB: o .text (~27 MB, quase todo o jogo traduzido, de perfil plano) rodava em páginas de
  4 KB, o mesmo problema que a A325 resolveu nos dados.
- A367 (`switch/source/codigo_2m.c`, chamado no início do main, antes de qualquer thread): os blocos de 2 MB inteiros
  dentro do .text (12 ou 13, conforme o endereço sorteado) são copiados para um bloco do heap alinhado a 2 MB, e cada
  um é mapeado de novo no mesmo endereço a partir da cópia (desfaz o mapeamento do carregador, mapeia a cópia, R-X).
  A troca é feita por uma rotina em assembly que fica em .text.unlikely (o começo do .text) e nunca está dentro do
  bloco que troca; se um passo falha, as páginas do carregador voltam. As páginas do carregador são achadas pelo heap
  que ele nos dá (o bloco travado que termina onde o nosso heap começa, do tamanho do NRO). Leva ~15 ms.
- As páginas antigas desses blocos viram heap livre que o malloc não alcança: vão para a memória sob demanda do jogo
  (`lazy_mem_donate` em lazy_mem.c), que só as usa quando o heap não tem mais bloco alinhado de 2 MB (antes do caminho
  antigo alinhado a 4 KB). O autoteste da memória de código no início usa uma delas, então esse caminho é conferido em
  toda abertura. Custo: a cópia, ~24-26 MB de heap.
- `sdmc:/switch/gow3/codigo_4k` (um arquivo que começa com `0` conta como ausente) desliga. Sem o handle do processo
  (o Eden) não é feito. Linha no log: `[MEM] A367 codigo em blocos de 2 MB: N de N blocos ...`.
- Console, save Cidade de Olímpia parado na caverna, fps sem trava de 30, bloom e profundidade de campo desligados (a
  main limita), uma abertura por modo: 2 MB 55,54 / 55,38 / 55,58 FPS, 4 KB 55,06 / 54,91 / 54,98 (+0,9%); main
  rodando 17,37-17,41 contra 17,50-17,54 ms por quadro. 0 crashes; todos os blocos trocados em todas as aberturas.
- Build pública (gerada do repositório) na mesma caverna: 56,87 FPS, main rodando 16,96 ms por quadro, 13 de 13 blocos,
  o autoteste com uma página emprestada ok, imagem normal. Nada muda no tradutor: o [Y] continua valendo.

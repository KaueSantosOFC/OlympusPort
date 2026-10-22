# Gráficos no Switch: GNM (PS4) → OpenGL (switch-mesa)

## Situação

O jogo já gera os command buffers GNM (PM4) e chama `sceGnmSubmitCommandBuffers` /
`sceVideoOutSubmitFlip`; hoje o runtime só processa fences/EOP (`switch/source/hle_gnm.c`) e
apresenta uma cor fixa (`gpu_deko3d.c`). O port de PC desenha com o video core do shadPS4
(Vulkan, `gpu/shadps4`, ~47 mil linhas) e o recompilador de shaders GCN → SPIR-V (~38 mil).

## Decisão de API

| | deko3d | OpenGL (switch-mesa 20.1, nouveau) |
|---|---|---|
| Compilar shader no console | não (só `uam` no PC) | sim (GLSL em tempo de execução) |
| Overhead | mínimo | maior (mesa), aceitável |
| Shaders do jogo | só com cache pré-compilado | traduzidos na hora |

Os shaders do PS4 dependem do estado em tempo de execução (formatos de vértice, render targets,
descritores lidos da memória), então precisam ser traduzidos no console: **OpenGL via
switch-mesa** (EGL + GL 4.3 core). SPIR-V não é aceito direto pelo nvc0 da Mesa 20.1, então:
GCN → (recompilador shadPS4) → SPIR-V → (SPIRV-Cross) → GLSL 430 → driver.

## Verificado (scratch/gltest)

NRO mínimo EGL + glad (`-lglad -lEGL -lglapi -ldrm_nouveau -lnx -lstdc++`) no Eden:
`GL_VERSION=4.3 (Core Profile) Mesa 20.1.0-rc3`, `GL_RENDERER=NV120`, GLSL 4.30, com
ARB_compute_shader, ARB_shader_storage_buffer_object, ARB_buffer_storage, ARB_texture_view,
ARB_texture_storage; sem ARB_gl_spirv. Diferente do swapchain deko3d, roda no emulador — o
caminho gráfico inteiro é testável no Eden. Cópia para o console: `out/switch_release/switch/gltest.nro`
(grava `sdmc:/switch/gltest.log`).

## Marcos

1. **G1 — captura de shaders** (feito): `switch/source/gpu_capture.c`, ativado por
   `sdmc:/switch/gow3/dump_shaders`; grava cada shader GCN único + registradores em
   `sdmc:/switch/gow3/shaders/`. Primeira captura no Eden: 59 VS, 59 PS, 1 CS (intro).
   Próximo: capturar também user data/descritores (o recompilador lê sharps) e montar um
   harness no PC (recompilador + SPIRV-Cross + glslang) para validar a tradução de todos.
2. **G2 — contexto EGL/GL** (feito): `switch/source/gpu_gl.c`, thread de GPU (núcleo 1, prio
   0x2B) dona do contexto GL 4.3; deko3d removido do build. Armadilha: o framebuffer do console
   de texto continua "device mapped" após consoleExit e o kernel recusa esse bloco do heap como
   pilha de thread (0xD401) — `quarantine_device_mapped_heap()` o retira do heap.
3. **G3 — processador de comandos** (feito, sem desenhar): submits vão para uma fila ordenada da
   thread de GPU (`gpu_queue_submit`), que executa o PM4, escreve fences/EOP e dispara eventos
   (trava HLE "externa"); flips entram na mesma fila. Registradores context/SH/uconfig e draws
   rastreados (`gnm_end_frame`). Medido no Eden: carregamento até ~750 draws/frame com 2 PS;
   laço do jogo ~220 draws, ~53 pixel shaders e 1 dispatch por frame; RT0 1920 px, RGBA8.
4. **G4 — recompilador no Switch** (feito): `switch/gpulib` (CMake + toolchain devkitA64) gera
   `libgow3shader.a` com o shader_recompiler do shadPS4 (72 arquivos), sirit, SPIRV-Cross e a cola
   `shim/gow3_shader.cpp` (API C em `shim/gow3_shader.h`): monta Info/RuntimeInfo/Profile a partir
   do arquivo de registradores (0xD000 dwords, layout `AmdGpu::Regs`, mantido por `hle_gnm.c`),
   emite SPIR-V e converte para GLSL 4.30. Dependências baixadas em `third_party/` (boost 1.86
   headers, fmt 11.0.2, SPIRV-Cross vulkan-sdk-1.3.290.0, magic_enum 0.9.6).
   Adaptações ao Switch:
   - SRT walker (o shadPS4 gera x86 com xbyak): `shim/xbyak/xbyak.h` grava as mesmas chamadas
     como bytecode e `shim/xbyak_interp.cpp` o interpreta com semântica x86; `srt.h` usa um
     handle (`SrtWalkerHandle`) no lugar do ponteiro de função fora do x86;
   - discard com `OpKill` (GL não tem demote) — `emit_spirv_special.cpp`, `emit_spirv.cpp`
     sob `__SWITCH__`;
   - GLSL: só variáveis de interface ativas (visões u8/u16 de buffers somem), blocos de extensão
     de tipos não usados removidos, `textureSamples()` → 1 (sem MSAA), dummy sampler para
     texelFetch, imagens+samplers combinados;
   - ASSERT/UNREACHABLE lançam exceção (shim/switch_log.cpp) e a tradução falha só para aquele
     shader; log via `gow3_shader_set_log`.
   Na thread de GPU, cada VS/PS/CS novo é traduzido e compilado (`glCompileShader`); falhas vão
   para o log e o GLSL para `sdmc:/switch/gow3/glsl_fail/`. Eden: 123 shaders, 0 falhas de
   tradução e 0 de compilação; desempenho inalterado.
   Pendências: chave por permutação (estado do RT/formatos), mapa de bindings para o G5.
   O build do PC (x86) não muda: as alterações no shadPS4 estão sob `__SWITCH__`/não-x86.
5. **G5 — primeiros draws** (em andamento): `switch/gpulib/shim/gow3_render.cpp` (C++, API em
   `gow3_render.h`, chamada pela thread de GPU):
   - programa GL por (VS, PS, rect list, formatos dos RTs); tradução por pipeline com bindings
     encadeados como no shadPS4 (VS primeiro; `TranslateStage` remapeia SSBO → índice de buffer
     da pipeline, pares imagem+sampler → unidades de textura, PushData → bloco `AuxData`, binding 0);
   - render targets (CB0..3) e depth como texturas GL por endereço, FBOs em cache;
   - por draw: PushData (viewport + ud_regs) num UBO de streaming, buffers do guest copiados num
     SSBO de streaming (deduplicados por frame), estado (viewport/clip control upper-left 0..1,
     blend, depth, cull, máscara de cor), RectList via geometry shader gerado (4º vértice como o
     TCS do shadPS4), índices 16/32 bits;
   - flip: buffers do VideoOut registrados (`gpu_register_buffers`) e o RT no endereço do buffer
     é copiado para a janela (`gow3_render_present`); `dump_frames` salva PPMs no SD.
   - render targets com o mesmo endereço em formatos diferentes (RGBA8/sRGB) viram texture views
     da mesma storage; trocar storage descarta os FBOs que a usavam. (Antes a textura era apagada
     e recriada a cada troca, com FBOs apontando para IDs reciclados: corrompia o heap dentro do
     Mesa — `bad_alloc` na tradução seguinte e crash em `lower_ubo_reference` no link.)
   - viewport com altura negativa (flip do PS4): altura absoluta + clip origin LOWER_LEFT, front
     face invertida junto; qualificadores flat/noperspective do PS copiados para as saídas do VS;
   - G5b: atributos de vértice pelo fetch shader (`ParseFetchShader`), V# → glVertexAttrib(I)Format
     + glBindVertexBuffer (divisor por step rate), base vertex/instance (`GetDrawOffsets`).
   Depuração no SD: `dump_frames` (PPMs), `show_busiest` (apresenta o alvo com mais draws),
   `no_render`, `no_draw_calls`, `no_gpu_draws`.
   - G5c: texturas (`gow3_texture.cpp`): detiling na CPU (port do `tiling.comp`), BC1–BC7
     comprimidos, mip reduzido (lado ≤ `tex_max_dim`, padrão 256), orçamento 32 MB/LRU; S# →
     sampler objects; alvos de render amostrados pela própria textura. `no_textures` desliga.
   Falta: compute, write-back de alvos para a memória do guest.
   **Eden não serve para testar o desenho**: o recompilador Maxwell dele não implementa o `LD`
   que o nouveau gera para SSBOs e o emulador congela depois de ~20 programas (o mesmo par de
   shaders linka sem problema isolado — scratch/gltest). O script cria `no_render` por padrão;
   `RENDER=1` desenha. O teste de desenho é no console.
6. **G6 — desempenho**: render a 540p, texturas reduzidas no carregamento (economia de memória:
   hoje 3185/3189 MB), MSAA desligado.

# Migração do renderer para deko3d

## Por quê

Medições no console (logs 56–61, `[GPU TEMPO]`) mostram que, depois do cache de vértices, o
maior custo de CPU por frame na gameplay é a chamada ao driver: 25–95 ms para ~2500 draws,
~30 µs por draw no Mesa/nouveau (switch-mesa 20.1). A GPU passa boa parte do frame esperando a
CPU. Com 2,2× menos pixels (`render_scale` 0,33), o ganho foi de só 15–25%. O deko3d grava
comandos diretamente, com custo por draw esperado de poucos µs.

## Shaders

O deko3d só aceita módulos DKSH (código Maxwell já compilado). O compilador é o UAM
(`third_party/uam`: GLSL do Mesa 19 → TGSI → nv50_ir/GM107), que normalmente roda no PC. O jogo
gera shaders em tempo de execução, então o UAM é embutido no NRO:

- `tools/uam_build/Containerfile`: imagem `gow3-uam-build` (devkitA64 + meson, bison/flex, mako
  e valgrind).
- Build nativo, que também gera o parser e o lexer: `meson setup out/uam_host && ninja -C out/uam_host`
  (dentro da imagem, com `-w /w/third_party/uam`).
- `tools/uam_build/build_switch.py`: recompila cada fonte do `compile_commands.json` nativo com o
  aarch64-none-elf, junta tudo com `ld -r` e deixa global só `gow3_uam_compile`
  (`switch/uam/gow3_uam.h`). Isso evita colisão com os símbolos do Mesa 20.1 do jogo.
  Saída: `out/uam_switch/gow3_uam.o`.
- `switch/uam/gow3_uam.cpp`: o `DekoCompiler` em memória, com o mesmo layout do
  `OutputDksh`. As mensagens vão do `stderr` para um buffer (`fmemopen`).
- **Correções no UAM** (bugs que só aparecem com várias compilações no mesmo processo; o `uam`
  de linha de comando compila um shader por processo, com o heap zerado):
  - `nv50_ir_emit_gm107.cpp`, `RegScores::wipe()` não zerava `base`;
  - `nv50_ir.cpp`, `Instruction::init()` não iniciava `sched`, que o escalonador lê da
    primeira instrução do bloco seguinte antes de visitá-lo; agora começa em 0x7e0, o valor do
    próprio escalonador, com as barreiras de espera em 0 como no heap zerado.
  - **Leituras e escritas globais (SSBOs) como `LD`/`ST` genéricos**, como no Mesa upstream, e não `LDG`/`STG` (a "fincs-edit"). O `LDG` passa pela unidade de textura (T1), o cliente das falhas de página dos logs 64–84 (log 85).
  - **Verificação** (`tools/uam_build/host_test.cpp`, antes dessa mudança): os 865 módulos compilados num único
    processo saem byte a byte iguais aos do `uam` de linha de comando; valgrind sem erros.
- **Restrições do UAM que afetam o backend:**
  - uniforms soltos são recusados: `gow3_tex_scale` e `SPIRV_Cross_BaseInstance` vão para UBOs;
  - sem `GL_ARB_derivative_control`: `dFdxFine`/`dFdyFine` viram `dFdx`/`dFdy`;
  - SSBOs sem verificação de limites, ou seja, sem a proteção do contexto robusto do GL;
  - sem linking: cada estágio é um módulo.
- **No PC:** com essas adaptações, 865 de 1212 estágios do cache compilaram antes delas e as
  únicas falhas eram as duas primeiras restrições.

## Etapas

1. **Prova de conceito** (`switch/deko_proto`, NRO separado):
   - o UAM compila no console dois shaders próprios e 40 programas do `shader_cache.bin`
     (adaptados);
   - o deko3d desenha 3000 quads por frame, cada um com `dkCmdBufPushConstants` e bind de
     vertex buffer, como o padrão do jogo;
   - mede-se o µs por draw para gravar os comandos;
   - log em `sdmc:/switch/gow3/deko_proto.log`.
   - **Eden:** o UAM roda (VS 122 ms incluindo a inicialização, PS 11 ms; os 80 estágios
     do jogo compilam), mas o próprio Eden aborta com `std::bad_alloc` no uso do deko3d; vale
     o console.
   - **Console (`.logs/thirtyninth`):**
     - shaders próprios: VS 4,1 ms, PS 2,4 ms;
     - 40 programas do jogo: 80/80 estágios, mediana de 59 ms por estágio, pior 1,38 s (contra
       ~627 ms por programa no Mesa GL);
     - 3000 draws por frame com push de UBO e bind de vertex buffer: gravar 0,46 ms
       (**0,15 µs por draw**, contra ~30 µs no GL), enviar 0,15 ms, frame fixo em 16,67 ms
       (60 fps);
     - a grade aparece correta na foto.
     - **Viabilidade confirmada.**
2. **Backend deko3d no renderer:** `switch/gpulib/shim/gow3_render_dk.cpp`, ativado por
   `sdmc:/switch/gow3/deko3d`. No modo deko3d o `gpu_gl.c` não cria EGL/Mesa; se o
   `gow3_dk_init` falhar, volta ao GL.
   - **Comum aos dois renderers** (`gow3_render_common.{h,cpp}`, movido do GL e validado no
     Eden): reescritas de GLSL, especialização, fast clears/metadados, cor de clear, offsets de
     draw, `GuestReadable`, `SampleSum`.
   - **Shaders:**
     - cada estágio é traduzido com bindings a partir de 0;
     - `AdaptForUam`: `gow3_tex_scale` e `SPIRV_Cross_BaseInstance` vão para o bloco
       `Gow3Draw` (UBO 1); derivadas finas viram grossas;
     - o UAM roda numa thread de compilação (núcleo 3 ou 2);
     - os módulos ficam em `sdmc:/switch/gow3/dksh/<hash>.dksh`, por estágio;
     - as variantes são traduzidas na thread de GPU (como no GL).
   - **Quadro:**
     - uma lista de comandos por frame, enviada no present;
     - dois slots, cada um com 24 MB de comandos e 40 MB (+16 de guarda) de upload, reusados
       depois da fence;
     - o L2, as imagens, os shaders e os descritores são invalidados no início de cada frame.
   - **Alvos:** `DkImage` por endereço, com views para outros formatos da mesma classe de
     tamanho. Nos buracos entre alvos de cor entra um alvo fantasma, porque o deko3d
     dereferencia todos os n primeiros.
   - **Estado:**
     - o dispositivo tem origem no canto superior esquerdo e profundidade 0..1;
     - os draws "lower-left" do GL usam o swizzle de viewport -Y;
     - profundidade near=zoffset, far=zoffset+zscale (com clamp para -w..w);
     - blend, cor, profundidade e rasterização vêm do mesmo mapeamento do GL.
   - **Buffers:**
     - SSBOs por estágio via ring;
     - `PushData` e `Gow3Draw` por `dkCmdBufPushConstants`;
     - vértices e índices num cache persistente de 64 MB (mesmas regras do GL), com
       atributos intercalados agrupados.
   - **Texturas:**
     - alvos amostrados por descritor (cópia quando o alvo também é o destino);
     - samplers a partir do S#;
     - **texturas do jogo ainda com placeholders brancos**.
   - **Present:** blit do alvo de vídeo para a swapchain (1280×720).
   - **Pendente:** texturas do jogo, dumps, timestamps de GPU e stencil.
3. **Troca por flag** e comparação com o GL no console.

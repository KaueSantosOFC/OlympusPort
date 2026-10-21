# Port de God of War III Remastered para Nintendo Switch Lite

Este documento descreve a engenharia, arquitetura e instruções práticas para o port de **God of War III Remastered** (originalmente de PlayStation 4 / x86-64) para o console portátil **Nintendo Switch Lite** (Nvidia Tegra X1 / ARM64 Cortex-A57), executando nativamente sob o sistema Horizon como Homebrew (`.nro` via libnx e deko3d).

---

## 1. O Desafio e a Solução Arquitetural

| Componente | PlayStation 4 (Original) | Nintendo Switch Lite (Port) | Estratégia de Portabilidade |
|---|---|---|---|
| **CPU** | 8x Jaguar x86-64 @ 1.6 GHz | 4x Cortex-A57 ARM64 (3 utilizáveis para app) @ 1.02 GHz (Boost até 1.785 GHz) | **Recompilador Estático x86-64 → C11 (`tools/x64recomp/`)**: o código do `eboot.bin` é traduzido offline para C e compilado diretamente com o devkitA64 para código nativo AArch64. |
| **GPU** | AMD GCN 1.84 TFLOPS | Nvidia Maxwell (~0.16–0.24 TFLOPS portátil) | **Backend deko3d (`switch/source/gpu_deko3d.c`)**: API nativa de baixíssimo overhead para Maxwell. |
| **RAM** | 8 GB GDDR5 (5056 MiB jogo) | 4 GB LPDDR4 (~3285 MiB modo Title Takeover) | **Corte de DMEM para 2560 MiB** + preservação da Video Arena stock (1.25 GiB) sem balão. |
| **Banda** | 176 GB/s | 25.6 GB/s | **MSAA desligado (`GOW3_NO_MSAA=1`)**, render target reduzido para **540p** (960×540). |
| **Tela** | 1080p | 720p (1280×720) 60 Hz | Resolução interna 540p / 720p com escala para tela LCD do Lite. |
| **Target FPS** | 60 FPS | **30 FPS travado** | Frametime clamp de 1/30s e VBlank a 30 Hz para evitar thermal throttling. |

---

## 2. Ajustes e "Capas" Aplicados ao Hardware do Switch

Para que o jogo caiba na memória e rode dentro do envelope térmico do Switch Lite:

1. **Patches de Resolução no XML (`patches/God_of_War_III_Remastered.xml`)**:
   - `Resolution Patch - Switch Lite 540p` (960×540): renderiza a 1/4 dos pixels do PS4 original, aliviando a GPU Maxwell.
   - `Resolution Patch - Switch Lite 720p` (1280×720): resolução nativa da tela do Switch Lite.
   - Ambos mantêm a Video Arena original em 1.25 GiB (sem o aumento para 2.25 GiB ou 4 GiB dos patches de PC que causariam esgotamento imediato de RAM).
2. **Desbloqueio de DMEM Reduzido (`src/runtime_memory.c`)**:
   - Variável `GOW3_DMEM_ALLOW_SMALL=1` permite que a memória direta fique abaixo dos 5056 MiB do PS4 de varejo (padrão de 2560 MiB para o Switch Lite).
   - Thread de telemetria `GOW3_MEM_REPORT=1` monitora páginas residentes (`mincore`) a cada 10 segundos.
3. **Perfil Switch Lite (`scripts/switch_profile.py`)**:
   - Variável `GOW3_PROFILE=switch-lite` aplica automaticamente os limites:
     - `GOW3_DMEM_MB=2560`
     - `GOW3_VBLANK_HZ=30`
     - `GOW3_NO_MSAA=1`
     - `GOW3_UPSCALER=none`

---

## 3. Recompilador Estático x86-64 (`tools/x64recomp/`)

Como o Nintendo Switch é ARM64 e não x86, ele não pode rodar o `eboot.bin` diretamente na CPU. O recompilador estático traduz as instruções x86-64 para código C11 portável:

- **Semântica de Zero-Extension**: Operações de 32 bits zeram a metade superior dos registradores de 64 bits.
- **Flags Aritméticas**: Cálculo explícito de Carry, Zero, Sign, Overflow, Parity.
- **Instruções Especiais**: Suporte a `movbe`, `popcnt`, `lzcnt`, `tzcnt`, `andn`, `rep movsb`, `rep stosb`.
- **SSE/AVX Escalar**: Suporte a operações aritméticas em ponto flutuante de 32 e 64 bits.

### Validação dos Testes
Os testes automatizados em `tools/x64recomp/tests/run_tests.sh` verificam:
- Cobertura de instruções: **100% de sucesso**.
- Execução diferencial de Fibonacci recursivo, zero-extension, loops e SSE: **todos aprovados**.
- Compilação cruzada para AArch64 Cortex-A57 (`-march=armv8-a+crc+crypto -mtune=cortex-a57 -Werror`): **compilado sem erros**.

---

## 4. O Homebrew Horizon (`switch/gow3_switch.nro`)

O esqueleto completo do aplicativo para Nintendo Switch encontra-se em `switch/`:
- `switch/Makefile`: compilação compatível com devkitA64 e regras de build `libnx`.
- `switch/source/main.c`: loop de eventos Horizon (`appletMainLoop`), tratamento do botão Home e saída com (+).
- `switch/source/gpu_deko3d.c`: gerenciador de swapchain e buffers de comando deko3d para a GPU Maxwell.
- `switch/source/runtime_nx.c`: gerenciamento de input (controles Joy-Con/Lite integrados) e overclock seguro (`clkrstSetClockRate`).

### Como compilar o `.nro`

Utilizando o container devkitA64 já configurado no projeto:
```bash
podman run --rm -v "$(pwd):/w:Z" -w "/w/switch" docker.io/devkitpro/devkita64:latest bash -c 'make clean && make'
```
O binário resultante estará em:
`switch/gow3_switch.nro`

---

## 5. Como Instalar e Testar no Switch Lite

1. No cartão MicroSD do Switch Lite desbloqueado (Atmosphère CFW):
   - Crie a pasta `switch/gow3/`
   - Copie `switch/gow3_switch.nro` para `switch/gow3/gow3_switch.nro`
2. No menu do Switch (Homebrew Menu via *Title Takeover* segurando R sobre um jogo instalado):
   - Abra o **God of War III Remastered (Switch Lite)**.
3. Para ajustar a resolução durante testes no PC:
   ```bash
   GOW3_PROFILE=switch-lite GOW3_SWITCH_RES=540p python run.py
   ```

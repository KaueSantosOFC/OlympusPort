# x64recomp: Recompilador Estático x86-64 para C (Alvo Nintendo Switch / ARM64)

Protótipo de recompilador estático projetado para converter binários ELF do PS4 (`eboot.bin` extraído) em código C11 portável para arquiteturas ARM64 (Nintendo Switch Lite / Cortex-A57 via devkitA64 / libnx).

Inspirado em projetos como *XenonRecomp* e *N64Recomp*, o `x64recomp` elimina o custo de tradução dinâmica de instruções (JIT) em runtime, permitindo que o compilador GCC/Clang do devkitA64 aplique otimizações agressivas (`-O2` / `-O3`, agendamento de instruções Cortex-A57, eliminação de código morto).

---

## 1. Arquitetura e Design

### Contexto de Execução (`X64Ctx`)
- **16 GPRs x86-64**: `rax`, `rcx`, `rdx`, `rbx`, `rsp`, `rbp`, `rsi`, `rdi`, `r8`..`r15`.
- **Semântica estrita de 32 bits**: em x86-64, qualquer escrita em registradores de 32 bits (ex.: `mov eax, ...`, `add ebx, ...`) zera compulsoriamente os 32 bits superiores do registrador de 64 bits correspondente. O gerador emite:
  ```c
  ctx->rbx = (uint64_t)(uint32_t)(val);
  ```
- **Flags aritméticas explícitas**: cálculo de `cf`, `zf`, `sf`, `of`, `pf`, `af` preservando a fidelidade exata de saltos condicionais (`jcc`).
- **Registradores Vetoriais/SSE/AVX**: 16 vetores de 256 bits (`X64Vec vec[16]`) representados como union de tipos primitivos (float escalar `f32[0]`, double `f64[0]`, inteiros `u32`/`u64`).
- **Despachador de chamadas indiretas**: tabela binária de RVA -> ponteiro de função C (`g_x64_dispatch_table`), permitindo chamadas indiretas e hooks HLE do runtime.

### Modelo de Memória
- **Memória Guest Identidade**: no Nintendo Switch (onde o espaço de endereçamento é AArch64 de 64-bit), ponteiro guest == ponteiro host dentro da região alocada.
- **Endereçamento RIP-relativo**: emitido como `ctx->image_base + target_rva` (compatível com PIE do PS4).

---

## 2. Instruções Suportadas no Protótipo

- **Movimentação e Carregamento**: `mov`, `movzx`, `movsx`, `movsxd`, `lea`, `push`, `pop`.
- **Aritmética e Lógica**: `add`, `sub`, `cmp`, `neg`, `inc`, `dec`, `and`, `or`, `xor`, `not`, `test`, `imul` (2 e 3 operandos).
- **Deslocamentos de Bits**: `shl`, `shr`, `sar` (imediato e variável via `cl`).
- **Extensões de Sinal**: `cdq`, `cqo`, `cdqe`.
- **Controle de Fluxo**: `jmp` direto, `call` direto, `ret`, saltos condicionais (`je`, `jne`, `jb`, `jae`, `jl`, `jge`, `jle`, `jg`, `js`, `jns`, `jp`, `jnp`, `jo`, `jno`), `setcc`.
- **Instruções Especiais / Haswell / BMI**: `movbe` (com `__builtin_bswap`), `popcnt`, `lzcnt`, `tzcnt`, `andn`, `nop`, `endbr64`.
- **Instruções de String**: `rep movsb`, `rep stosb` (mapeadas para `memmove` e `memset`).
- **Ponto Flutuante Escalar (SSE)**: `movss`, `movsd`, `movaps`, `movups`, `movdqa`, `movdqu`, `addss`, `subss`, `mulss`, `divss`, `xorps`, `pxor`.

---

## 3. Como Rodar e Testar

### Requisitos
- Python com `iced-x86` (ambiente virtual `.venv-nx`).
- Podman/Docker para os testes em contêineres (`gcc:14` e `devkitpro/devkita64`).

### Executando os Testes Diferenciais e Cross-Compile
Basta executar o script automatizado:
```bash
./tools/x64recomp/tests/run_tests.sh
```

O script realiza:
1. Montagem e link de casos de teste reais em assembly x86-64 (`asm_cases.s`).
2. Recompilação do ELF para C11 (`generated.c`).
3. Compilação e execução diferencial nativa no contêiner GCC 14, validando:
   - Fibonacci recursivo (chamadas, pilha, retornos).
   - Semântica de zero-extension de 32 bits.
   - Operações lógicas, shifts e loops.
   - Instruções Haswell/BMI (`popcnt`, `lzcnt`, `tzcnt`).
   - Ponto flutuante escalar SSE.
4. Compilação cruzada com `aarch64-none-elf-gcc` do devkitA64 para o Nintendo Switch Lite (Cortex-A57, `-march=armv8-a+crc+crypto -mtune=cortex-a57 -fPIE -Werror`).

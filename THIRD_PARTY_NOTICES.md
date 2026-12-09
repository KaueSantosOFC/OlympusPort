# Créditos e licenças de terceiros

O OlympusPort é distribuído sob a GNU GPL v2 ou posterior ([LICENSE](LICENSE)). Os componentes abaixo mantêm as suas
próprias licenças; o texto de cada uma está na pasta do componente.

## Projetos de onde este código vem

| Projeto | Autor | Uso | Licença |
|---|---|---|---|
| [SpartanPort](https://github.com/FelipePrado0/SpartanPort) | Felipe Prado | Base do projeto (o port de PC de God of War III Remastered): o runtime em `src/`, a preparação da dump (`scripts/prepare.py`, `scripts/link_modules.py`) e os locais de patch de `scripts/game_patches.py` | GPL-2.0-or-later |
| [bloodborne_pc](https://github.com/deadinside28/bloodborne_pc) | deadinside28 | Origem do SpartanPort (port nativo) | ver o repositório |
| [bloodborne_pc para Windows](https://github.com/Supermedo/bloodborne_pc) | Supermedo (Mohammed Albarghouthi) | Origem do SpartanPort | ver o repositório |
| [GOW3rehooked](https://github.com/cuesta4/GOW3rehooked) | cuesta4 | Catálogo e contrato de variantes de shader (`tools/aot/contrato.cpp`), leitura das receitas de shader (`tools/aot`, `tools/recipes`), correções de jogo portadas em `scripts/game_hooks.py`, `scripts/game_patches.py`, `switch/source/x64ctx.c`, `switch/source/camera_diag.c` e `switch/gpulib/shim/gow3_render_dk.cpp` (cada trecho indica a origem) | GPL-2.0-or-later |
| [shadPS4 (fork `eltutz`)](https://github.com/cuesta4/shadPS4/tree/eltutz) | cuesta4 | Correções de renderização de God of War III no shadPS4 vendorizado | GPL-2.0-or-later |
| [GoldHEN Cheat Repository](https://github.com/GoldHEN/GoldHEN_Cheat_Repository) | Celogamez | Endereço da vida infinita usado nos testes (`live_cmd "vidainf"`) | ver o repositório |

## Código vendorizado

| Componente | Pasta | Licença |
|---|---|---|
| [shadPS4](https://github.com/shadps4-emu/shadPS4) (recompilador de shaders, definições da GPU; commit em `gpu/VENDOR.txt`, mudanças marcadas com `gow3:`) | `gpu/shadps4` | GPL-2.0-or-later |
| [sirit](https://github.com/shadps4-emu/sirit) | `gpu/third_party/sirit` | BSD-3-Clause |
| [SPIRV-Headers](https://github.com/KhronosGroup/SPIRV-Headers) | `gpu/third_party/sirit/externals/SPIRV-Headers` | MIT (Khronos) |
| Cabeçalhos de registradores GCN (AMD) | `gpu/third_party/gcn` | MIT (AMD, no cabeçalho de cada arquivo) |
| [half](https://half.sourceforge.net) | `gpu/third_party/half` | MIT |
| [SPIRV-Cross](https://github.com/KhronosGroup/SPIRV-Cross) (só os arquivos usados) | `third_party/SPIRV-Cross` | Apache-2.0 |
| [deko3d](https://github.com/devkitPro/deko3d) | `third_party/deko3d` | zlib |
| [UAM](https://github.com/devkitPro/uam) (com mudanças nossas para o console) | `third_party/uam` | zlib; `mesa-imported/`: MIT (Mesa) |
| [LibAtrac9](https://github.com/Thealexbarney/LibAtrac9) (com otimizações nossas, PCM idêntico ao original) | `third_party/LibAtrac9` | MIT |
| [Boost](https://www.boost.org) (só os cabeçalhos usados) | `third_party/boost` | BSL-1.0 |
| [{fmt}](https://github.com/fmtlib/fmt) | `third_party/fmt` | MIT |
| [magic_enum](https://github.com/Neargye/magic_enum) | `third_party/magic_enum` | MIT |
| [rpmalloc](https://github.com/mjansson/rpmalloc) (adaptado ao Switch) | `switch/source/precomp/rpmalloc_nx.*` | domínio público / MIT |
| [xxHash](https://github.com/Cyan4973/xxHash) | `tools/aot/include*/xxhash.h` | BSD-2-Clause |
| [LZ4](https://github.com/lz4/lz4) 1.10.0 (só a biblioteca: `lz4.c`, `lz4hc.c`; o NRO usa a `liblz4` dos portlibs do devkitPro) | `third_party/lz4` | BSD-2-Clause |

`switch/gpulib/shim/xbyak/` não é o [Xbyak](https://github.com/herumi/xbyak): é um substituto nosso com a mesma
interface, que grava as chamadas como bytecode para o walker de SRT do shadPS4 rodar no ARM.

## Usados no build ou nos testes (não incluídos)

[devkitPro](https://devkitpro.org) (devkitA64, libnx, deko3d, portlibs como FFmpeg, FreeType e HarfBuzz),
[sys-botbase](https://github.com/masagrator/sys-botbase) (testes no console),
[Sphaira](https://github.com/ITotalJustice/sphaira) (forwarder) e [Atmosphère](https://github.com/Atmosphere-NX/Atmosphere).

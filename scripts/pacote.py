#!/usr/bin/env python3
"""From your PS4 dump to the Switch package, every step in order (gerar.sh runs it in the build container).

    python3 scripts/pacote.py <dump> [--de ETAPA] [--ate ETAPA] [--jobs N] [--limpo] [--receitas FILE]

<dump> is the game's folder with the 01.02 update applied (eboot.bin, sce_module, sce_sys, EXEC). Steps:

  imagem   scripts/prepare.py and scripts/link_modules.py: out/eboot.elf and out/boot-linked.bin (the executable
           linked with the modules the game ships, libc and Fios2)
  codigo   switch/source/game/ from scratch: scripts/recompile_all.py (translation, game_patches.py, promote_regs.py),
           then the passes in the order they were made against: direct_calls, game_hooks, frame_stages, abi_calls,
           live_calls, shuffles, spin_local, inline_leaves, pshufb_tbl
  uam      out/uam_switch/gow3_uam.o (tools/uam_build/build_switch.py, after UAM's native build in out/uam_host)
  gpulib   switch/gpulib/build/libgow3shader.a (CMake): shader translation and the deko3d renderer
  nro      switch/gow3_switch.nro
  pacote   out/pacote/: what goes on the SD card, with LEIA-ME.txt

--de / --ate run a part (e.g. --de nro after changing only switch/source). --limpo removes the build folders first.
--receitas copies GOW3rehooked's recipes-hash2-aes.bin into the package (for the console's shader pre-compiling [Y]).

The dump and the outputs are checked against scripts/referencia.json, the tested build (CUSA01623 01.02): another
dump only gives a warning, since the hooks and patches look for exact code. A developer who changes a pass records
the new reference with --gravar-referencia after testing the build.
"""
import argparse, hashlib, json, os, shutil, struct, subprocess, sys, time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GAME = ROOT / 'switch/source/game'
REF = ROOT / 'scripts/referencia.json'
LOG = ROOT / 'out/gerar.log'
STEPS = ['imagem', 'codigo', 'uam', 'gpulib', 'nro', 'pacote']
PASSES = ['direct_calls', 'game_hooks', 'frame_stages', 'abi_calls', 'live_calls', 'shuffles', 'spin_local',
          'inline_leaves', 'pshufb_tbl']
TITLE, APP_VER = 'CUSA01623', '01.02'


def run(cmd, cwd=ROOT, show=4):
    """cmd with its output in out/gerar.log; the last lines shown (all of the end on failure)."""
    with open(LOG, 'a') as log:
        log.write(f'\n$ {" ".join(map(str, cmd))}   (em {cwd})\n')
        log.flush()
        p = subprocess.run([str(c) for c in cmd], cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        log.write(p.stdout)
    lines = [l for l in p.stdout.splitlines() if l.strip()]
    for l in lines[-(30 if p.returncode else show):] if show or p.returncode else []:
        print('    ' + l[:200])
    if p.returncode:
        sys.exit(f'\nFALHOU ({p.returncode}): {" ".join(map(str, cmd))}\nlog completo: {LOG.relative_to(ROOT)}')


def py(script, *args, show=2):
    run([sys.executable, ROOT / 'scripts' / f'{script}.py', *args], show=show)


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
    return h.hexdigest()


def code_digest():
    """One hash of the generated code (every file of switch/source/game, by name and content)."""
    h = hashlib.sha256()
    for p in sorted(GAME.iterdir()):
        h.update(p.name.encode() + b'\0' + p.read_bytes() + b'\0')
    return h.hexdigest()


def param_sfo(path):
    d = path.read_bytes()
    _, _, keys, data, n = struct.unpack_from('<5I', d, 0)
    out = {}
    for i in range(n):
        ko, fmt, ln, _, do = struct.unpack_from('<HHIII', d, 20 + 16 * i)
        k = d[keys + ko:d.index(b'\0', keys + ko)].decode()
        v = d[data + do:data + do + ln]
        out[k] = struct.unpack('<I', v[:4])[0] if fmt == 0x0404 else v.rstrip(b'\0').decode(errors='replace')
    return out


def check(name, value, ref):
    if not ref.get(name):
        return
    print(f'    {name}: ' + ('igual ao build testado' if value == ref[name] else
                             'DIFERENTE do build testado (outra dump ou scripts mudados: teste antes de distribuir)'))


def step_imagem(a, ref):
    for need in ('eboot.bin', 'sce_module/libc.prx', 'sce_module/libSceFios2.prx', 'sce_sys/param.sfo'):
        if not (a.dump / need).exists():
            sys.exit(f'a dump nao tem {need}: aponte para a pasta do jogo (com eboot.bin, sce_module, sce_sys, EXEC)')
    sfo = param_sfo(a.dump / 'sce_sys/param.sfo')
    print(f'    dump: {sfo.get("TITLE_ID")} versao {sfo.get("APP_VER")}')
    if (sfo.get('TITLE_ID'), sfo.get('APP_VER')) != (TITLE, APP_VER):
        print(f'    AVISO: testado so com {TITLE} {APP_VER} (a dump com a atualizacao aplicada)')
    py('prepare', a.dump, '--out', ROOT / 'out')
    py('link_modules', a.dump, '--out', ROOT / 'out', show=1)
    check('eboot_elf', sha256(ROOT / 'out/eboot.elf'), ref)
    check('boot_linked', sha256(ROOT / 'out/boot-linked.bin'), ref)


def step_codigo(a, ref):
    if not (ROOT / 'out/boot-linked.bin').exists():
        sys.exit('falta out/boot-linked.bin: rode a etapa imagem')
    shutil.rmtree(GAME, ignore_errors=True)  # from scratch: recompile_all also seeds from an existing table
    py('recompile_all', show=1)
    for p in PASSES:
        py(p, show=1)
    check('codigo', code_digest(), ref)


def step_uam(a, ref):
    if not (ROOT / 'out/uam_host/build.ninja').exists():
        run(['meson', 'setup', '-Dbuildtype=release', 'out/uam_host', 'third_party/uam'], show=0)
    run(['ninja', '-C', 'out/uam_host'], show=0)
    run([sys.executable, 'tools/uam_build/build_switch.py'], show=1)


def step_gpulib(a, ref):
    build = ROOT / 'switch/gpulib/build'
    build.mkdir(parents=True, exist_ok=True)
    if not (build / 'CMakeCache.txt').exists():
        run(['cmake', '-DCMAKE_TOOLCHAIN_FILE=/opt/devkitpro/cmake/Switch.cmake', '-DCMAKE_BUILD_TYPE=Release', '..'],
            cwd=build, show=0)
    run(['make', f'-j{a.jobs}'], cwd=build, show=1)


def step_nro(a, ref):
    if not (GAME / 'dispatch_table.c').exists():
        sys.exit('falta switch/source/game: rode a etapa codigo')
    run(['make', f'-j{a.jobs}'], cwd=ROOT / 'switch', show=1)


def step_pacote(a, ref):
    out = ROOT / 'out/pacote'
    shutil.rmtree(out, ignore_errors=True)
    sd = out / 'switch/gow3'
    sd.mkdir(parents=True)
    shutil.copy2(ROOT / 'switch/gow3_switch.nro', sd)
    shutil.copy2(ROOT / 'out/boot-linked.bin', sd)
    if a.receitas:
        shutil.copy2(a.receitas, sd / 'recipes-hash2-aes.bin')
    (out / 'LEIA-ME.txt').write_text(f"""OlympusPort - pacote gerado da sua dump ({time.strftime('%Y-%m-%d %H:%M')})

1. Copie a pasta "switch" daqui para a raiz do cartao SD.
2. Copie a sua dump ({TITLE}, atualizacao {APP_VER}: a pasta com eboot.bin, sce_module, sce_sys e EXEC)
   para sdmc:/switch/gow3/game/{TITLE}/
3. No Sphaira, crie um forwarder de sdmc:/switch/gow3/gow3_switch.nro (espaco de enderecos de 39 bits,
   4 nucleos) e abra o jogo sempre por ele.
4. Shaders: na primeira abertura, [Y] pre-compila o cache do jogo inteiro no console (~45 min); precisa de
   sdmc:/switch/gow3/recipes-hash2-aes.bin, do GOW3rehooked (https://github.com/cuesta4/GOW3rehooked,
   GPL v2 ou posterior){' (ja incluido)' if a.receitas else ''}. Sem ele, os shaders compilam enquanto voce joga.

No jogo, + e - juntos abrem o menu de opcoes. Nao distribua este pacote: ele vem da sua copia do jogo.
""")
    size = sum(p.stat().st_size for p in out.rglob('*') if p.is_file())
    print(f'    {out.relative_to(ROOT)}: {size / 1e6:.0f} MB')


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('dump', type=Path, nargs='?')
    ap.add_argument('--de', choices=STEPS, default=STEPS[0])
    ap.add_argument('--ate', choices=STEPS, default=STEPS[-1])
    ap.add_argument('--jobs', type=int, default=os.cpu_count())
    ap.add_argument('--limpo', action='store_true')
    ap.add_argument('--receitas', type=Path)
    ap.add_argument('--gravar-referencia', action='store_true')
    a = ap.parse_args()
    ref = json.loads(REF.read_text()) if REF.exists() else {}
    if a.gravar_referencia:
        ref = {'dump': f'{TITLE} {APP_VER}', 'eboot_elf': sha256(ROOT / 'out/eboot.elf'),
               'boot_linked': sha256(ROOT / 'out/boot-linked.bin'), 'codigo': code_digest()}
        REF.write_text(json.dumps(ref, indent=2) + '\n')
        print(f'{REF.relative_to(ROOT)} gravado')
        return
    steps = STEPS[STEPS.index(a.de):STEPS.index(a.ate) + 1]
    if 'imagem' in steps and not a.dump:
        ap.error('a etapa imagem precisa da pasta da dump')
    if a.receitas and not a.receitas.is_file():
        ap.error(f'{a.receitas} nao existe')
    (ROOT / 'out').mkdir(exist_ok=True)
    LOG.write_text('')
    if a.limpo:
        for d in ('switch/build', 'switch/gpulib/build', 'out/uam_host', 'out/uam_switch'):
            shutil.rmtree(ROOT / d, ignore_errors=True)
    t0 = time.time()
    for s in steps:
        t = time.time()
        print(f'== {s}')
        globals()['step_' + s](a, ref)
        print(f'   {time.time() - t:.0f} s')
    print(f'\npronto em {(time.time() - t0) / 60:.1f} min' + ('; o pacote esta em out/pacote' if 'pacote' in steps else ''))


if __name__ == '__main__':
    main()

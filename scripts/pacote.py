#!/usr/bin/env python3
"""From your PS4 dump to the Switch package, every step in order (gerar.sh runs it in the build container).

    python3 scripts/pacote.py <dump> [--atualizacao DIR] [--de ETAPA] [--ate ETAPA] [--jobs N] [--limpo]
                              [--receitas FILE] [--jogo-em DIR] [--sem-jogo] [--com-bonus] [--wads-originais]

<dump> is the game's folder (eboot.bin, sce_module, sce_sys, EXEC) with the 01.02 update applied, or the base game
with the update's folder in --atualizacao (its eboot.bin, sce_module and sce_sys are used). Steps:

  imagem   scripts/prepare.py and scripts/link_modules.py: out/eboot.elf and out/boot-linked.bin (the executable
           linked with the modules the game ships, libc and Fios2)
  codigo   switch/source/game/ from scratch: scripts/recompile_all.py (translation, game_patches.py, promote_regs.py),
           then the passes in the order they were made against: direct_calls, game_hooks, frame_stages, abi_calls,
           live_calls, shuffles, spin_local, inline_leaves, pshufb_tbl, perm_neon, ret_rip, import_calls
  uam      out/uam_switch/gow3_uam.o (tools/uam_build/build_switch.py, after UAM's native build in out/uam_host)
  gpulib   switch/gpulib/build/libgow3shader.a (CMake): shader translation and the deko3d renderer
  nro      switch/gow3_switch.nro
  pacote   out/pacote/: what goes on the SD card, with LEIA-ME.txt
  jogo     out/jogo_sd/switch/gow3/game/CUSA01623/: the game for the SD card (A306), base and update merged, the WADs
           compressed (tools/wadz/wadz_pack, the format of switch/source/wadz.c that the console reads) and without
           the bonus videos (16 GB): about 24 GB instead of 48. A run again copies only what changed.
           --jogo-em DIR writes it under DIR (the SD card itself, for one); --sem-jogo skips it; --com-bonus keeps
           the bonus videos; --wads-originais copies the WADs as they are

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
STEPS = ['imagem', 'codigo', 'uam', 'gpulib', 'nro', 'pacote', 'jogo']
PASSES = ['direct_calls', 'game_hooks', 'frame_stages', 'abi_calls', 'live_calls', 'shuffles', 'spin_local',
          'inline_leaves', 'pshufb_tbl', 'perm_neon', 'ret_rip', 'import_calls']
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


def game_folder(a):
    """The dump, or with --atualizacao a view of the base game with the update's eboot.bin, sce_module and sce_sys
    (links in out/jogo; nothing is copied or changed)."""
    if not a.atualizacao:
        return a.dump
    view = ROOT / 'out/jogo'
    shutil.rmtree(view, ignore_errors=True)
    view.mkdir(parents=True)
    for e in a.dump.iterdir():
        (view / e.name).symlink_to(e)
    for name in ('eboot.bin', 'sce_module', 'sce_sys'):
        if (a.atualizacao / name).exists():
            (view / name).unlink(missing_ok=True)
            (view / name).symlink_to(a.atualizacao / name)
    return view


def step_imagem(a, ref):
    game = game_folder(a)
    for need in ('eboot.bin', 'sce_module/libc.prx', 'sce_module/libSceFios2.prx', 'sce_sys/param.sfo'):
        if not (game / need).exists():
            sys.exit(f'a dump nao tem {need}: aponte para a pasta do jogo (com eboot.bin, sce_module, sce_sys, EXEC)')
    sfo = param_sfo(game / 'sce_sys/param.sfo')
    print(f'    dump: {sfo.get("TITLE_ID")} versao {sfo.get("APP_VER")}' + (' (base + atualizacao)' if a.atualizacao else ''))
    if (sfo.get('TITLE_ID'), sfo.get('APP_VER')) != (TITLE, APP_VER):
        print(f'    AVISO: testado so com {TITLE} {APP_VER} (a dump com a atualizacao aplicada)')
    py('prepare', game, '--out', ROOT / 'out')
    py('link_modules', game, '--out', ROOT / 'out', show=1)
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
    for name, text in readme_texts(a.receitas is not None).items():
        (out / name).write_text(text)
    size = sum(p.stat().st_size for p in out.rglob('*') if p.is_file())
    print(f'    {out.relative_to(ROOT)}: {size / 1e6:.0f} MB')


# ---- jogo (A306): the game for the SD card ----------------------------------------------------------------------
BONUS = ('EXEC/CINEMATICS/BONUS', 'EXEC/SOUNDS/STREAMS_PS4/CINEMATICS/BONUS')


def is_bonus(rel):
    """A bonus video or its sound (Treasures > Videos): the game shows a notice when one is missing (hle_file.c)."""
    r = rel.upper()
    return r.startswith(BONUS) and r.endswith(('.BSF', '.XVAG'))


def is_wad(rel):
    r = rel.upper()
    return r.startswith('EXEC/WAD/') and r.endswith('.WAD')


def wadz_plain_size(path):
    """The plain size in a compressed WAD's header (switch/include/wadz.h), or None for any other file."""
    try:
        with open(path, 'rb') as f:
            h = f.read(24)
    except OSError:
        return None
    return struct.unpack_from('<Q', h, 16)[0] if len(h) == 24 and h[:8] == b'G3WADZ01' else None


def run_live(cmd):
    """cmd with its lines shown as they come (and in out/gerar.log)."""
    with open(LOG, 'a') as log:
        log.write(f'\n$ {" ".join(map(str, cmd))}\n')
        p = subprocess.Popen([str(c) for c in cmd], cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        for line in p.stdout:
            log.write(line)
            log.flush()
            print('    ' + line.rstrip()[:200], flush=True)
        if p.wait():
            sys.exit(f'\nFALHOU ({p.returncode}): {" ".join(map(str, cmd))}\nlog completo: {LOG.relative_to(ROOT)}')


def step_jogo(a, ref):
    if a.sem_jogo:
        print('    pulado (--sem-jogo): copie a sua dump para o SD')
        return
    if not a.dump:  # --de nro and the like, over a build already made
        print('    pulado (sem a pasta da dump)')
        return
    dest = (a.jogo_em or ROOT / 'out/jogo_sd') / 'switch/gow3/game' / TITLE
    files = {}
    for root in [a.dump] + ([a.atualizacao] if a.atualizacao else []):  # the update over the base
        for p in root.rglob('*'):
            if p.is_file():
                rel = p.relative_to(root).as_posix()
                if a.com_bonus or not is_bonus(rel):
                    files[rel] = p
    copies, packs = [], []
    for rel, src in sorted(files.items()):
        dst, st = dest / rel, src.stat()
        have = dst.stat() if dst.is_file() else None
        fresh = have is not None and have.st_mtime >= st.st_mtime - 2  # FAT keeps 2 s
        if is_wad(rel) and not a.wads_originais:
            if not (fresh and wadz_plain_size(dst) == st.st_size):
                packs.append((src, dst, st.st_size))
        elif not (fresh and have.st_size == st.st_size and wadz_plain_size(dst) is None):
            copies.append((src, dst, st.st_size))
    # a run cut short leaves *.tmp (the copies' and wadz_pack's); nothing else there is removed (it may be the SD)
    stale = [p for p in dest.rglob('*.tmp') if p.is_file()] if dest.is_dir() else []
    for p in stale:
        p.unlink()
    dest.mkdir(parents=True, exist_ok=True)
    need = sum(s for *_, s in copies) + sum(s for *_, s in packs) * 2 // 3 + (256 << 20)
    free = shutil.disk_usage(dest).free
    print(f'    {dest}: {len(copies)} arquivos a copiar, {len(packs)} WADs a compactar'
          f'{", sem os videos bonus" if not a.com_bonus else ""} (~{need / 1e9:.1f} GB; {free / 1e9:.1f} GB livres)'
          + (f'; {len(stale)} restos .tmp removidos' if stale else ''), flush=True)
    if free < need:
        sys.exit(f'espaco insuficiente em {dest}: precisa de ~{need / 1e9:.1f} GB, ha {free / 1e9:.1f} GB')
    total, done, shown = sum(s for *_, s in copies), 0, time.time()
    for src, dst, size in copies:
        dst.parent.mkdir(parents=True, exist_ok=True)
        tmp = dst.with_name(dst.name + '.tmp')
        shutil.copy2(src, tmp)  # with the time, for the next run's check
        os.replace(tmp, dst)
        done += size
        if time.time() - shown > 5:
            print(f'    copia: {done / 1e9:.1f} de {total / 1e9:.1f} GB', flush=True)
            shown = time.time()
    if packs:
        tool = ROOT / 'out/wadz_pack'
        sources = ['tools/wadz/wadz_pack.c', 'switch/source/wadz.c', 'switch/include/wadz.h', 'third_party/lz4/lz4.c',
                   'third_party/lz4/lz4hc.c']
        if not tool.exists() or any((ROOT / f).stat().st_mtime > tool.stat().st_mtime for f in sources):
            run(['gcc', '-O2', '-Ithird_party/lz4', '-o', tool, 'tools/wadz/wadz_pack.c', 'switch/source/wadz.c',
                 'third_party/lz4/lz4.c', 'third_party/lz4/lz4hc.c', '-lpthread'], show=0)
        for _, dst, _ in packs:
            dst.parent.mkdir(parents=True, exist_ok=True)
        listing = ROOT / 'out/wadz_lista.txt'
        listing.write_text(''.join(f'{src}\t{dst}\n' for src, dst, _ in packs))
        run_live([tool, '-j', str(a.jobs), '-n', '6', listing])
    size = sum(p.stat().st_size for p in dest.rglob('*') if p.is_file())
    print(f'    {dest}: {size / 1e9:.1f} GB')


def readme_texts(recipes):
    """LEIA-ME.txt, README.txt and LEAME.txt for the package (Portuguese, English, Spanish)."""
    when = time.strftime('%Y-%m-%d %H:%M')
    inc = {'pt': ' (ja incluido)', 'en': ' (already included)', 'es': ' (ya incluido)'} if recipes else {}
    return {
        'LEIA-ME.txt': f"""OlympusPort - pacote gerado da sua dump ({when})

1. Copie a pasta "switch" daqui para a raiz do cartao SD.
2. O jogo: copie a pasta "switch" de out/jogo_sd para a raiz do cartao SD (a dump com os WADs compactados e sem
   os videos bonus, ~24 GB; feita pela etapa jogo do gerador). Gerado com --sem-jogo: copie a sua dump ({TITLE},
   atualizacao {APP_VER}: a pasta com eboot.bin, sce_module, sce_sys e EXEC) para sdmc:/switch/gow3/game/{TITLE}/
   (base e atualizacao separadas: copie a base e depois a atualizacao por cima).
3. No Sphaira, crie um forwarder de sdmc:/switch/gow3/gow3_switch.nro (espaco de enderecos de 39 bits, 4 nucleos)
   e abra o jogo sempre por ele.
4. Shaders: na primeira abertura, [Y] pre-compila o cache do jogo inteiro no console (~45 min). Precisa de
   sdmc:/switch/gow3/recipes-hash2-aes.bin, do GOW3rehooked (https://github.com/cuesta4/GOW3rehooked, GPL v2 ou
   posterior){inc.get('pt', '')}. Sem ele, os shaders compilam enquanto voce joga.

No jogo, + e - juntos abrem o menu de opcoes. Nao distribua este pacote: ele vem da sua copia do jogo.
""",
        'README.txt': f"""OlympusPort - package built from your dump ({when})

1. Copy the "switch" folder from here to the root of the SD card.
2. The game: copy the "switch" folder from out/jogo_sd to the root of the SD card (the dump with the WADs
   compressed and without the bonus videos, ~24 GB; made by the generator's game step). Built with --sem-jogo: copy
   your dump ({TITLE}, update {APP_VER}: the folder with eboot.bin, sce_module, sce_sys and EXEC) to
   sdmc:/switch/gow3/game/{TITLE}/  (base game and update apart: copy the base, then the update over it).
3. In Sphaira, create a forwarder of sdmc:/switch/gow3/gow3_switch.nro (39-bit address space, 4 cores) and always
   start the game from it.
4. Shaders: on the first start, [Y] pre-compiles the whole game's shader cache on the console (~45 min). It needs
   sdmc:/switch/gow3/recipes-hash2-aes.bin, from GOW3rehooked (https://github.com/cuesta4/GOW3rehooked, GPL v2 or
   later){inc.get('en', '')}. Without it, shaders compile while you play.

In game, + and - together open the options menu. Do not share this package: it comes from your copy of the game.
""",
        'LEAME.txt': f"""OlympusPort - paquete generado desde tu dump ({when})

1. Copia la carpeta "switch" de aqui a la raiz de la tarjeta SD.
2. El juego: copia la carpeta "switch" de out/jogo_sd a la raiz de la tarjeta SD (el dump con los WAD
   comprimidos y sin los videos extra, ~24 GB; hecho por el paso juego del generador). Generado con --sem-jogo:
   copia tu dump ({TITLE}, actualizacion {APP_VER}: la carpeta con eboot.bin, sce_module, sce_sys y EXEC) a
   sdmc:/switch/gow3/game/{TITLE}/  (juego base y actualizacion separados: copia la base y luego la actualizacion
   encima).
3. En Sphaira, crea un forwarder de sdmc:/switch/gow3/gow3_switch.nro (espacio de direcciones de 39 bits, 4
   nucleos) y abre el juego siempre desde el.
4. Shaders: en el primer inicio, [Y] precompila la cache de shaders de todo el juego en la consola (~45 min).
   Necesita sdmc:/switch/gow3/recipes-hash2-aes.bin, de GOW3rehooked (https://github.com/cuesta4/GOW3rehooked, GPL
   v2 o posterior){inc.get('es', '')}. Sin el, los shaders se compilan mientras juegas.

En el juego, + y - juntos abren el menu de opciones. No compartas este paquete: viene de tu copia del juego.
""",
    }


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('dump', type=Path, nargs='?')
    ap.add_argument('--atualizacao', type=Path)
    ap.add_argument('--de', choices=STEPS, default=STEPS[0])
    ap.add_argument('--ate', choices=STEPS, default=STEPS[-1])
    ap.add_argument('--jobs', type=int, default=os.cpu_count())
    ap.add_argument('--limpo', action='store_true')
    ap.add_argument('--receitas', type=Path)
    ap.add_argument('--gravar-referencia', action='store_true')
    ap.add_argument('--jogo-em', type=Path)
    ap.add_argument('--sem-jogo', action='store_true')
    ap.add_argument('--com-bonus', action='store_true')
    ap.add_argument('--wads-originais', action='store_true')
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
    if a.atualizacao and not (a.atualizacao / 'sce_sys/param.sfo').is_file():
        ap.error(f'{a.atualizacao}: nao parece a pasta de uma atualizacao (falta sce_sys/param.sfo)')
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
    print(f'\npronto em {(time.time() - t0) / 60:.1f} min' + ('; o pacote esta em out/pacote' if 'pacote' in steps else '')
          + ('; o jogo para o SD em ' + str(a.jogo_em or 'out/jogo_sd') if 'jogo' in steps and a.dump and not a.sem_jogo else ''))


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""OlympusPort generator: from your PS4 dump to the Switch package, on Linux, Windows or macOS.

    python3 gerar.py                      a window: pick the dump folder, it is checked, then "Generate"
    python3 gerar.py <dump> [options]     the same from the command line
        --atualizacao <dir>   the 01.02 update, when it is in a folder apart from the base game (found by itself
                              when it sits next to the game)
        --receitas <file>     GOW3rehooked's recipes-hash2-aes.bin, copied into the package
        --volume / --pasta    build inside a container volume (default on Windows and macOS, where the folder
                              shared with the container is slow) / in this folder (default on Linux)
        --jogo-em <dir>       where the game for the SD card goes (default out/jogo_sd; the SD card itself works)
        --sem-jogo            only the package: copy your dump to the SD card yourself
        --com-bonus           keep the bonus videos (16 GB more)
        --idioma pt|en|es     the language of the messages (default: the system's)
        anything else goes to scripts/pacote.py (--de, --ate, --jobs, --limpo, --wads-originais; see its --help)

It needs Podman or Docker (on Windows and macOS, Docker Desktop or Podman Desktop) and Python 3 with only its
standard library (tkinter for the window). Every build step runs in the container of tools/container/Containerfile,
built on the first run. The package ends up in out/pacote; the game for the SD card in out/jogo_sd (the WADs
compressed, without the bonus videos: about 24 GB instead of 48).
"""
import hashlib, locale, os, platform, queue, shlex, shutil, subprocess, sys, threading
from pathlib import Path

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT / 'scripts'))
import prepare  # noqa: E402  (standard library only: the SELF and param.sfo readers)

TITLE, APP_VER, TESTED_WADS = 'CUSA01623', '01.02', 410
STEPS = ['imagem', 'codigo', 'uam', 'gpulib', 'nro', 'pacote', 'jogo']
VOLUME = 'olympusport-w'
OK, WARN, ERROR = '✓', '!', '✗'

TEXTS = {
    'pt': {
        'title': 'OlympusPort - gerar o pacote do Switch',
        'dump': 'Pasta da dump', 'update': 'Atualização (se separada)', 'recipes': 'Receitas do GOW3rehooked (opcional)',
        'choose': 'Escolher…', 'generate': 'Gerar pacote', 'open': 'Abrir pasta do pacote', 'check': 'Verificação',
        'pick_dump': 'Escolha a pasta da sua dump do God of War III Remastered.',
        'steps': {'imagem': 'imagem', 'codigo': 'código', 'uam': 'UAM', 'gpulib': 'gpulib', 'nro': 'NRO',
                  'pacote': 'pacote', 'jogo': 'jogo'},
        'not_dir': 'A pasta não existe.',
        'pkg': 'Esta pasta tem arquivos .pkg: extraia o jogo do PKG primeiro (a pasta com eboot.bin, sce_sys e EXEC).',
        'no_game': 'Não achei o jogo aqui: escolha a pasta que tem eboot.bin, sce_module, sce_sys e EXEC.',
        'used_sub': 'Usando a subpasta {name}.',
        'bad_sfo': 'sce_sys/param.sfo ausente ou inválido: a dump está incompleta.',
        'other_game': 'Esta dump é de outro jogo ({title}, {id}).',
        'region': '{id}: só {tid} foi testado no Switch; outra região pode não funcionar.',
        'game': 'God of War III Remastered, {id}, versão {ver}.',
        'only_update': 'Isto é só a atualização: escolha a pasta do jogo base (e esta em "Atualização").',
        'update_found': 'Atualização {ver} encontrada em {path}.',
        'update_bad': 'A pasta de atualização é da versão {ver}; o testado é a {want}.',
        'needs_update': 'O jogo está na versão {ver}: falta a atualização {want} (aplicada ou numa pasta ao lado).',
        'version_other': 'Versão {ver}: só a {want} foi testada.',
        'eboot_ok': 'eboot.bin sem criptografia.',
        'eboot_enc': 'eboot.bin criptografado: a dump precisa ser descriptografada (eboot e módulos em texto claro).',
        'eboot_bad': 'eboot.bin inválido: {err}',
        'module_missing': 'Falta sce_module/{name}.',
        'wads': '{n} arquivos WAD{extra}.',
        'wads_few': ' (o jogo completo tem {want}: confira a cópia)',
        'no_exec': 'Sem EXEC/WAD: para gerar o NRO não precisa, mas o cartão SD precisa do jogo completo.',
        'size': 'Tamanho da dump: {gb:.1f} GB.',
        'ready': 'Pronto para gerar.', 'not_ready': 'Corrija o que está marcado com ✗.',
        'no_engine': 'Precisa do Podman ou do Docker (no Windows: Docker Desktop ou Podman Desktop).',
        'engine_down': '{ct} não respondeu: abra o Docker Desktop / Podman Desktop (ou inicie o serviço) e tente de novo.',
        'building_image': 'Montando a imagem de build (só na primeira vez, alguns minutos)…',
        'syncing': 'Copiando os fontes para o volume {vol}…',
        'done': 'Pronto! O pacote está em {path}. Leia o LEIA-ME.txt.',
        'done_game': 'O jogo para o cartão SD está em {path}: copie a pasta "switch" de lá para a raiz do cartão.',
        'game_opt': 'Preparar o jogo para o cartão SD (WADs compactados: ~24 GB em vez de 48)',
        'bonus_opt': 'Manter os vídeos bônus (16 GB a mais)',
        'failed': 'Falhou. O log completo está em out/gerar.log.',
        'no_tk': 'Sem tkinter para a janela: rode "python3 gerar.py <pasta da dump>" ou instale o tkinter.',
    },
    'en': {
        'title': 'OlympusPort - build the Switch package',
        'dump': 'Dump folder', 'update': 'Update (if apart)', 'recipes': 'GOW3rehooked recipes (optional)',
        'choose': 'Choose…', 'generate': 'Build package', 'open': 'Open package folder', 'check': 'Check',
        'pick_dump': 'Choose the folder of your God of War III Remastered dump.',
        'steps': {'imagem': 'image', 'codigo': 'code', 'uam': 'UAM', 'gpulib': 'gpulib', 'nro': 'NRO',
                  'pacote': 'package', 'jogo': 'game'},
        'not_dir': 'The folder does not exist.',
        'pkg': 'This folder has .pkg files: extract the game from the PKG first (the folder with eboot.bin, sce_sys '
               'and EXEC).',
        'no_game': 'No game found here: choose the folder that has eboot.bin, sce_module, sce_sys and EXEC.',
        'used_sub': 'Using the subfolder {name}.',
        'bad_sfo': 'sce_sys/param.sfo missing or invalid: the dump is incomplete.',
        'other_game': 'This dump is another game ({title}, {id}).',
        'region': '{id}: only {tid} was tested on the Switch; another region may not work.',
        'game': 'God of War III Remastered, {id}, version {ver}.',
        'only_update': 'This is only the update: choose the base game folder (and this one as "Update").',
        'update_found': 'Update {ver} found in {path}.',
        'update_bad': 'The update folder is version {ver}; {want} is the tested one.',
        'needs_update': 'The game is version {ver}: the {want} update is missing (applied, or in a folder next to it).',
        'version_other': 'Version {ver}: only {want} was tested.',
        'eboot_ok': 'eboot.bin is not encrypted.',
        'eboot_enc': 'eboot.bin is encrypted: the dump must be decrypted (eboot and modules in plain form).',
        'eboot_bad': 'invalid eboot.bin: {err}',
        'module_missing': 'sce_module/{name} is missing.',
        'wads': '{n} WAD files{extra}.',
        'wads_few': ' (the full game has {want}: check the copy)',
        'no_exec': 'No EXEC/WAD: not needed to build the NRO, but the SD card needs the full game.',
        'size': 'Dump size: {gb:.1f} GB.',
        'ready': 'Ready to build.', 'not_ready': 'Fix what is marked with ✗.',
        'no_engine': 'Podman or Docker is needed (on Windows: Docker Desktop or Podman Desktop).',
        'engine_down': '{ct} did not answer: open Docker Desktop / Podman Desktop (or start the service) and try again.',
        'building_image': 'Building the build image (first time only, a few minutes)…',
        'syncing': 'Copying the sources to the volume {vol}…',
        'done': 'Done! The package is in {path}. Read README.txt.',
        'done_game': 'The game for the SD card is in {path}: copy the "switch" folder from there to the card\'s root.',
        'game_opt': 'Prepare the game for the SD card (compressed WADs: ~24 GB instead of 48)',
        'bonus_opt': 'Keep the bonus videos (16 GB more)',
        'failed': 'Failed. The full log is in out/gerar.log.',
        'no_tk': 'No tkinter for the window: run "python3 gerar.py <dump folder>" or install tkinter.',
    },
    'es': {
        'title': 'OlympusPort - generar el paquete de Switch',
        'dump': 'Carpeta del dump', 'update': 'Actualización (si está aparte)',
        'recipes': 'Recetas de GOW3rehooked (opcional)',
        'choose': 'Elegir…', 'generate': 'Generar paquete', 'open': 'Abrir carpeta del paquete', 'check': 'Verificación',
        'pick_dump': 'Elige la carpeta de tu dump de God of War III Remastered.',
        'steps': {'imagem': 'imagen', 'codigo': 'código', 'uam': 'UAM', 'gpulib': 'gpulib', 'nro': 'NRO',
                  'pacote': 'paquete', 'jogo': 'juego'},
        'not_dir': 'La carpeta no existe.',
        'pkg': 'Esta carpeta tiene archivos .pkg: extrae primero el juego del PKG (la carpeta con eboot.bin, sce_sys '
               'y EXEC).',
        'no_game': 'No encontré el juego aquí: elige la carpeta que tiene eboot.bin, sce_module, sce_sys y EXEC.',
        'used_sub': 'Usando la subcarpeta {name}.',
        'bad_sfo': 'sce_sys/param.sfo falta o no es válido: el dump está incompleto.',
        'other_game': 'Este dump es de otro juego ({title}, {id}).',
        'region': '{id}: solo {tid} se probó en la Switch; otra región puede no funcionar.',
        'game': 'God of War III Remastered, {id}, versión {ver}.',
        'only_update': 'Esto es solo la actualización: elige la carpeta del juego base (y esta como "Actualización").',
        'update_found': 'Actualización {ver} encontrada en {path}.',
        'update_bad': 'La carpeta de actualización es la versión {ver}; la probada es la {want}.',
        'needs_update': 'El juego está en la versión {ver}: falta la actualización {want} (aplicada o en una carpeta '
                        'al lado).',
        'version_other': 'Versión {ver}: solo la {want} fue probada.',
        'eboot_ok': 'eboot.bin sin cifrar.',
        'eboot_enc': 'eboot.bin cifrado: el dump debe estar descifrado (eboot y módulos en claro).',
        'eboot_bad': 'eboot.bin no válido: {err}',
        'module_missing': 'Falta sce_module/{name}.',
        'wads': '{n} archivos WAD{extra}.',
        'wads_few': ' (el juego completo tiene {want}: revisa la copia)',
        'no_exec': 'Sin EXEC/WAD: no hace falta para generar el NRO, pero la tarjeta SD necesita el juego completo.',
        'size': 'Tamaño del dump: {gb:.1f} GB.',
        'ready': 'Listo para generar.', 'not_ready': 'Corrige lo marcado con ✗.',
        'no_engine': 'Hace falta Podman o Docker (en Windows: Docker Desktop o Podman Desktop).',
        'engine_down': '{ct} no respondió: abre Docker Desktop / Podman Desktop (o inicia el servicio) e inténtalo de '
                       'nuevo.',
        'building_image': 'Creando la imagen de compilación (solo la primera vez, unos minutos)…',
        'syncing': 'Copiando las fuentes al volumen {vol}…',
        'done': '¡Listo! El paquete está en {path}. Lee LEAME.txt.',
        'done_game': 'El juego para la tarjeta SD está en {path}: copia la carpeta "switch" de allí a la raíz de la '
                     'tarjeta.',
        'game_opt': 'Preparar el juego para la tarjeta SD (WAD comprimidos: ~24 GB en vez de 48)',
        'bonus_opt': 'Conservar los vídeos extra (16 GB más)',
        'failed': 'Falló. El log completo está en out/gerar.log.',
        'no_tk': 'Sin tkinter para la ventana: ejecuta "python3 gerar.py <carpeta del dump>" o instala tkinter.',
    },
}


def system_language():
    names = [os.environ.get(k, '') for k in ('OLYMPUS_LANG', 'LC_ALL', 'LC_MESSAGES', 'LANG')]
    try:
        names.append(locale.getlocale()[0] or '')
    except ValueError:
        pass
    for n in names:
        n = n.lower()
        if n.startswith('pt') or n.startswith('portuguese'):
            return 'pt'
        if n.startswith('es') or n.startswith('spanish'):
            return 'es'
        if n and not n.startswith(('c.', 'posix')) and n != 'c':
            return 'en'
    return 'en'


LANG = system_language()


def t(key, **kw):
    return TEXTS[LANG][key].format(**kw) if kw else TEXTS[LANG][key]


# ---- the dump -------------------------------------------------------------------------------------------------

def find_game(path):
    """The game folder: this one, or the one subfolder that holds a game (the parent was picked)."""
    if (path / 'eboot.bin').is_file():
        return path
    subs = sorted(d for d in path.iterdir() if d.is_dir() and (d / 'eboot.bin').is_file()) if path.is_dir() else []
    full = [d for d in subs if (d / 'EXEC').is_dir()]
    return full[0] if len(full) == 1 else subs[0] if len(subs) == 1 else None


def find_update(game, title_id):
    """An update folder (param.sfo of the same title, category gp) next to the game."""
    for d in sorted(game.parent.iterdir()):
        if d == game or not d.is_dir():
            continue
        sfo = prepare.read_sfo(d / 'sce_sys/param.sfo')
        if sfo and sfo.get('TITLE_ID') == title_id and sfo.get('CATEGORY') == 'gp' and not (d / 'EXEC/WAD').is_dir():
            return d
    return None


def folder_size(path):
    total = 0
    for dirpath, _, files in os.walk(path):
        for f in files:
            try:
                total += os.path.getsize(os.path.join(dirpath, f))
            except OSError:
                pass
    return total


def identify(path, update=None):
    """(game folder or None, update folder or None, [(mark, text)], ok) for the folder the user gave."""
    lines = []
    path = Path(path).expanduser()
    if not path.is_dir():
        return None, None, [(ERROR, t('not_dir'))], False
    game = find_game(path)
    if game is None:
        has_pkg = any(p.suffix.lower() == '.pkg' for p in path.iterdir())
        return None, None, [(ERROR, t('pkg') if has_pkg else t('no_game'))], False
    if game != path:
        lines.append((OK, t('used_sub', name=game.name)))
    sfo = prepare.read_sfo(game / 'sce_sys/param.sfo')
    if not sfo:
        return game, None, lines + [(ERROR, t('bad_sfo'))], False
    tid, ver, cat = sfo.get('TITLE_ID', '?'), sfo.get('APP_VER', '?'), sfo.get('CATEGORY', '')
    if 'GOD OF WAR' not in str(sfo.get('TITLE', '')).upper() or 'III' not in str(sfo.get('TITLE', '')).upper():
        return game, None, lines + [(ERROR, t('other_game', title=sfo.get('TITLE', '?'), id=tid))], False
    has_wads = (game / 'EXEC/WAD').is_dir()
    if cat == 'gp' and not has_wads:
        return game, None, lines + [(ERROR, t('only_update'))], False
    lines.append((OK if tid == TITLE else WARN, t('game', id=tid, ver=ver)))
    if tid != TITLE:
        lines.append((WARN, t('region', id=tid, tid=TITLE)))
    update = Path(update).expanduser() if update else None
    if ver != APP_VER and update is None:
        update = find_update(game, tid)
    if update:
        usfo = prepare.read_sfo(update / 'sce_sys/param.sfo') or {}
        uver = usfo.get('APP_VER', '?')
        lines.append((OK if uver == APP_VER else WARN,
                      t('update_found', ver=uver, path=update) if uver == APP_VER else t('update_bad', ver=uver, want=APP_VER)))
    elif ver != APP_VER:
        lines.append((ERROR if ver < APP_VER else WARN,
                      t('needs_update', ver=ver, want=APP_VER) if ver < APP_VER else t('version_other', ver=ver, want=APP_VER)))
    src = update if update and (update / 'eboot.bin').is_file() else game
    try:
        prepare.parse_self(prepare.read_self(src / 'eboot.bin'))
        lines.append((OK, t('eboot_ok')))
    except (ValueError, OSError) as e:
        lines.append((ERROR, t('eboot_enc') if 'encrypted' in str(e) else t('eboot_bad', err=e)))
    for name in ('libc.prx', 'libSceFios2.prx'):
        if not ((update and (update / 'sce_module' / name).is_file()) or (game / 'sce_module' / name).is_file()):
            lines.append((ERROR, t('module_missing', name=name)))
    if has_wads:
        n = sum(1 for p in (game / 'EXEC/WAD').rglob('*') if p.suffix.upper() == '.WAD')
        lines.append((OK if n >= TESTED_WADS else WARN, t('wads', n=n, extra='' if n >= TESTED_WADS else t('wads_few', want=TESTED_WADS))))
    else:
        lines.append((WARN, t('no_exec')))
    ok = not any(m == ERROR for m, _ in lines)
    return game, update, lines, ok


# ---- the container ---------------------------------------------------------------------------------------------

# On Windows the window runs under pythonw (no console): each podman/docker call would open a console window of
# its own without this
QUIET = {'creationflags': subprocess.CREATE_NO_WINDOW} if os.name == 'nt' else {}


def engine():
    for name in ('podman', 'docker'):
        if shutil.which(name):
            return name
    return None


def bind(src, dst, readonly=False):
    return ['--mount', f'type=bind,src={src},dst={dst}' + (',readonly' if readonly else '')]


def stream(cmd, out):
    """Runs cmd, every output line to out(); the exit code."""
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding='utf-8',
                         errors='replace', bufsize=1, **QUIET)
    for line in p.stdout:
        out(line.rstrip('\n'))
    return p.wait()


def build(game, update, recipes, extra, out, volume=None, game_out=None):
    """The whole build in the container; the exit code. out() gets every line. With no game, only pacote.py's
    options (--de nro, --help...): the later steps over the build already made (in the volume, there). game_out:
    the folder for the game for the SD card (step jogo), out/jogo_sd by default; bound to the container as it is,
    also in a volume (big files, written once)."""
    ct = engine()
    if not ct:
        out(t('no_engine'))
        return 1
    if subprocess.run([ct, 'info'], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, **QUIET).returncode:
        out(t('engine_down', ct=ct))
        return 1
    if volume is None:
        volume = platform.system() != 'Linux'
    containerfile = ROOT / 'tools/container/Containerfile'
    tag = 'olympusport-build:' + hashlib.sha256(containerfile.read_bytes()).hexdigest()[:12]
    if not subprocess.run([ct, 'images', '-q', tag], capture_output=True, text=True, **QUIET).stdout.strip():
        out(t('building_image'))
        if stream([ct, 'build', '-t', tag, '-f', str(containerfile), str(containerfile.parent)], out):
            return 1
    base = [ct, 'run', '--rm', '--security-opt', 'label=disable', '-e', 'HOME=/tmp', '-e', 'PYTHONUNBUFFERED=1']
    if ct == 'docker' and hasattr(os, 'getuid'):
        base += ['--user', f'{os.getuid()}:{os.getgid()}']
    (ROOT / 'out').mkdir(exist_ok=True)
    args = (['/dump'] + (['--atualizacao', '/atualizacao'] if update else []) if game else []) + list(extra)
    mounts = (bind(game, '/dump', True) if game else []) + (bind(update, '/atualizacao', True) if update else [])
    if game and '--sem-jogo' not in extra:
        game_out = Path(game_out) if game_out else ROOT / 'out/jogo_sd'
        game_out.mkdir(parents=True, exist_ok=True)
        mounts += bind(game_out.resolve(), '/jogo_sd')
        args += ['--jogo-em', '/jogo_sd']
    if recipes:
        shutil.copyfile(recipes, ROOT / 'out/receitas.bin')
    if not volume:
        if recipes:
            args += ['--receitas', 'out/receitas.bin']
        return stream(base + bind(ROOT, '/w') + mounts + ['-w', '/w', tag, 'python3', 'scripts/pacote.py'] + args, out)
    # in a volume: the sources copied in (not out/, .git or the build folders), the package copied back to out/
    out(t('syncing', vol=VOLUME))
    subprocess.run([ct, 'volume', 'create', VOLUME], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, **QUIET)
    sync = ('cd /src && tar -cf - --exclude=./out --exclude=./.git --exclude=./switch/build --exclude=./switch/gpulib/build '
            '--exclude=./switch/source/game . | tar -xf - -C /w')
    if stream(base + bind(ROOT, '/src', True) + ['--mount', f'type=volume,src={VOLUME},dst=/w', tag, 'sh', '-c', sync], out):
        return 1
    if recipes:
        args += ['--receitas', '/saida/receitas.bin']
    run = (shlex.join(['python3', 'scripts/pacote.py'] + args) + '; rc=$?; cp out/gerar.log /saida/ 2>/dev/null; '
           'if [ $rc = 0 ] && [ -d out/pacote ]; then rm -rf /saida/pacote && cp -r out/pacote /saida/; fi; exit $rc')
    return stream(base + ['--mount', f'type=volume,src={VOLUME},dst=/w'] + bind(ROOT / 'out', '/saida') + mounts +
                  ['-w', '/w', tag, 'sh', '-c', run], out)


def open_folder(path):
    if platform.system() == 'Windows':
        os.startfile(path)  # noqa: S606
    else:
        subprocess.Popen(['open' if platform.system() == 'Darwin' else 'xdg-open', str(path)])


# ---- command line -------------------------------------------------------------------------------------------------

def cli(argv):
    dump, update, recipes, volume, game_out, extra = None, None, None, None, None, []
    it = iter(argv)
    for a in it:
        if a == '--atualizacao':
            update = next(it)
        elif a == '--receitas':
            recipes = next(it)
        elif a == '--jogo-em':
            game_out = next(it)
        elif a in ('--volume', '--pasta'):
            volume = a == '--volume'
        elif a in ('--de', '--ate', '--jobs'):
            extra += [a, next(it)]
        elif a.startswith('-') or dump:
            extra.append(a)
        else:
            dump = a
    if dump is None:  # only pacote.py options (--de nro, --gravar-referencia...): no dump to check
        game = None
    else:
        game, update, lines, ok = identify(dump, update)
        for mark, text in lines:
            print(f'{mark} {text}', flush=True)
        if not ok:
            print(t('not_ready'))
            return 1
    rc = build(game, update, recipes, extra, lambda line: print(line, flush=True), volume, game_out)
    last = extra[extra.index('--ate') + 1] if '--ate' in extra[:-1] else STEPS[-1]
    if rc or last in ('pacote', 'jogo'):
        print(t('done', path=ROOT / 'out/pacote') if rc == 0 else t('failed'))
    if rc == 0 and game and last == 'jogo' and '--sem-jogo' not in extra:
        print(t('done_game', path=Path(game_out or ROOT / 'out/jogo_sd').resolve()))
    return rc


# ---- the window ---------------------------------------------------------------------------------------------------

def window():
    import tkinter as tk
    from tkinter import filedialog, scrolledtext, ttk

    root = tk.Tk()
    root.title(t('title'))
    root.minsize(760, 560)
    frm = ttk.Frame(root, padding=12)
    frm.pack(fill='both', expand=True)
    frm.columnconfigure(1, weight=1)
    v_dump, v_update, v_recipes = tk.StringVar(), tk.StringVar(), tk.StringVar()
    state = {'game': None, 'update': None, 'ok': False, 'running': False}
    lines_q = queue.Queue()

    def pick(var, folder=True):
        p = filedialog.askdirectory() if folder else filedialog.askopenfilename()
        if p:
            var.set(p)
            check()

    for row, (label, var, folder) in enumerate([(t('dump'), v_dump, True), (t('update'), v_update, True),
                                                 (t('recipes'), v_recipes, False)]):
        ttk.Label(frm, text=label).grid(row=row, column=0, sticky='w', pady=3)
        e = ttk.Entry(frm, textvariable=var)
        e.grid(row=row, column=1, sticky='ew', padx=6)
        e.bind('<FocusOut>', lambda _e: check())
        ttk.Button(frm, text=t('choose'), command=lambda v=var, f=folder: pick(v, f)).grid(row=row, column=2)

    box = ttk.LabelFrame(frm, text=t('check'), padding=8)
    box.grid(row=3, column=0, columnspan=3, sticky='ew', pady=8)
    report = tk.Text(box, height=7, wrap='word', relief='flat', background=root.cget('background'), font='TkDefaultFont')
    report.pack(fill='x')
    for tag, color in ((OK, '#1a7f37'), (WARN, '#9a6700'), (ERROR, '#cf222e')):
        report.tag_configure(tag, foreground=color)

    v_game, v_bonus = tk.BooleanVar(value=True), tk.BooleanVar(value=False)
    opts = ttk.Frame(frm)
    opts.grid(row=4, column=0, columnspan=3, sticky='w', pady=(0, 6))
    ttk.Checkbutton(opts, text=t('game_opt'), variable=v_game).pack(anchor='w')
    ttk.Checkbutton(opts, text=t('bonus_opt'), variable=v_bonus).pack(anchor='w', padx=(20, 0))

    steps = ttk.Frame(frm)
    steps.grid(row=5, column=0, columnspan=3, sticky='w')
    step_labels = {}
    for i, s in enumerate(STEPS):
        step_labels[s] = ttk.Label(steps, text='○ ' + t('steps')[s], width=12)
        step_labels[s].grid(row=0, column=i, padx=2)

    buttons = ttk.Frame(frm)
    buttons.grid(row=6, column=0, columnspan=3, sticky='w', pady=8)
    b_gen = ttk.Button(buttons, text=t('generate'), state='disabled')
    b_gen.pack(side='left')
    b_open = ttk.Button(buttons, text=t('open'), state='disabled', command=lambda: open_folder(ROOT / 'out/pacote'))
    b_open.pack(side='left', padx=8)

    log = scrolledtext.ScrolledText(frm, height=14, font='TkFixedFont')
    log.grid(row=7, column=0, columnspan=3, sticky='nsew')
    frm.rowconfigure(7, weight=1)

    def show(lines, ok):
        report.configure(state='normal')
        report.delete('1.0', 'end')
        for mark, text in lines:
            report.insert('end', f'{mark} ', mark)
            report.insert('end', text + '\n')
        report.insert('end', t('ready') if ok else t('not_ready'), OK if ok else ERROR)
        report.configure(state='disabled')

    def check():
        if state['running'] or not v_dump.get().strip():
            return
        game, update, lines, ok = identify(v_dump.get().strip(), v_update.get().strip() or None)
        state.update(game=game, update=update, ok=ok)
        if update and not v_update.get().strip():
            v_update.set(str(update))
        show(lines, ok)
        b_gen.configure(state='normal' if ok else 'disabled')

    def generate():
        state['running'] = True
        b_gen.configure(state='disabled')
        b_open.configure(state='disabled')
        log.delete('1.0', 'end')
        for s in STEPS:
            step_labels[s].configure(text='○ ' + t('steps')[s])
        recipes = v_recipes.get().strip() or None
        extra = (['--com-bonus'] if v_bonus.get() else []) if v_game.get() else ['--sem-jogo']
        state['with_game'] = v_game.get()

        def work():
            rc = build(state['game'], state['update'], recipes, extra, lines_q.put)
            lines_q.put(('FIM', rc))
        threading.Thread(target=work, daemon=True).start()

    b_gen.configure(command=generate)
    current = {'step': None}

    def poll():
        try:
            while True:
                item = lines_q.get_nowait()
                if isinstance(item, tuple):
                    rc = item[1]
                    if current['step']:
                        step_labels[current['step']].configure(text=('✓ ' if rc == 0 else '✗ ') + t('steps')[current['step']])
                    log.insert('end', '\n' + (t('done', path=ROOT / 'out/pacote') if rc == 0 else t('failed')) + '\n')
                    if rc == 0 and state.get('with_game'):
                        log.insert('end', t('done_game', path=(ROOT / 'out/jogo_sd').resolve()) + '\n')
                    state['running'] = False
                    b_gen.configure(state='normal')
                    if rc == 0:
                        b_open.configure(state='normal')
                else:
                    if item.startswith('== ') and item[3:].strip() in STEPS:
                        if current['step']:
                            step_labels[current['step']].configure(text='✓ ' + t('steps')[current['step']])
                        current['step'] = item[3:].strip()
                        step_labels[current['step']].configure(text='▶ ' + t('steps')[current['step']])
                    log.insert('end', item + '\n')
                log.see('end')
        except queue.Empty:
            pass
        root.after(100, poll)

    report.insert('end', t('pick_dump'))
    report.configure(state='disabled')
    poll()
    root.mainloop()


HELP = {
    'en': __doc__,
    'pt': """Gerador do OlympusPort: da sua dump do PS4 ao pacote do Switch, no Linux, Windows ou macOS.

    python3 gerar.py                      uma janela: escolha a pasta da dump, ela é conferida, e "Gerar"
    python3 gerar.py <dump> [opções]      o mesmo pela linha de comando
        --atualizacao <pasta> a atualização 01.02, quando está numa pasta separada do jogo base (achada sozinha
                              quando fica ao lado do jogo)
        --receitas <arquivo>  o recipes-hash2-aes.bin do GOW3rehooked, copiado para o pacote
        --volume / --pasta    build dentro de um volume do contêiner (padrão no Windows e no macOS, onde a pasta
                              compartilhada com o contêiner é lenta) / nesta pasta (padrão no Linux)
        --jogo-em <pasta>     onde fica o jogo para o cartão SD (padrão out/jogo_sd; pode ser o próprio cartão)
        --sem-jogo            só o pacote: você copia a sua dump para o cartão SD
        --com-bonus           mantém os vídeos bônus (16 GB a mais)
        --idioma pt|en|es     o idioma das mensagens (padrão: o do sistema)
        o resto vai para scripts/pacote.py (--de, --ate, --jobs, --limpo, --wads-originais; veja o --help dele)

Precisa do Podman ou do Docker (no Windows e no macOS, Docker Desktop ou Podman Desktop) e do Python 3 só com a
biblioteca padrão (tkinter para a janela). Cada etapa do build roda no contêiner de tools/container/Containerfile,
montado na primeira vez. O pacote fica em out/pacote; o jogo para o cartão SD em out/jogo_sd (os WADs
compactados, sem os vídeos bônus: uns 24 GB em vez de 48).
""",
    'es': """Generador de OlympusPort: de tu dump de PS4 al paquete de Switch, en Linux, Windows o macOS.

    python3 gerar.py                      una ventana: elige la carpeta del dump, se verifica, y "Generar"
    python3 gerar.py <dump> [opciones]    lo mismo desde la línea de comandos
        --atualizacao <dir>   la actualización 01.02, cuando está en una carpeta aparte del juego base (se
                              encuentra sola cuando está al lado del juego)
        --receitas <archivo>  el recipes-hash2-aes.bin de GOW3rehooked, copiado al paquete
        --volume / --pasta    compilar dentro de un volumen del contenedor (por defecto en Windows y macOS, donde la
                              carpeta compartida con el contenedor es lenta) / en esta carpeta (por defecto en Linux)
        --jogo-em <dir>       dónde va el juego para la tarjeta SD (por defecto out/jogo_sd; sirve la propia
                              tarjeta)
        --sem-jogo            solo el paquete: copias tu dump a la tarjeta SD
        --com-bonus           conserva los vídeos extra (16 GB más)
        --idioma pt|en|es     el idioma de los mensajes (por defecto: el del sistema)
        lo demás va a scripts/pacote.py (--de, --ate, --jobs, --limpo, --wads-originais; ver su --help)

Necesita Podman o Docker (en Windows y macOS, Docker Desktop o Podman Desktop) y Python 3 solo con su biblioteca
estándar (tkinter para la ventana). Cada paso de la compilación corre en el contenedor de
tools/container/Containerfile, preparado la primera vez. El paquete queda en out/pacote; el juego para la
tarjeta SD en out/jogo_sd (los WAD comprimidos, sin los vídeos extra: unos 24 GB en vez de 48).
""",
}


def main():
    global LANG
    argv = sys.argv[1:]
    if '--idioma' in argv:
        i = argv.index('--idioma')
        LANG = argv[i + 1] if i + 1 < len(argv) and argv[i + 1] in TEXTS else LANG
        del argv[i:i + 2]
    if argv in ([], ['--janela']):
        try:
            import tkinter  # noqa: F401
        except ImportError:
            print(t('no_tk'))
            print(HELP[LANG])
            return 1
        window()
        return 0
    if argv in (['-h'], ['--help']):
        print(HELP[LANG])
        return 0
    return cli(argv)


if __name__ == '__main__':
    sys.exit(main())

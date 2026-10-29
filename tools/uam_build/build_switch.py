#!/usr/bin/env python3
"""Builds UAM (third_party/uam) for the Switch as one object, out/uam_switch/gow3_uam.o, that
exports only the functions of switch/uam/gow3_uam.h.

Runs inside the gow3-uam-build image (tools/uam_build/Containerfile), after the native build
(meson setup out/uam_host; ninja -C out/uam_host), whose compile_commands.json gives every
source with its flags and whose build directory holds the generated parser/lexer sources:

  podman run --rm --security-opt label=disable -v $PWD:/w -w /w gow3-uam-build \\
      python3 tools/uam_build/build_switch.py

Every UAM object and the interface are linked with ld -r and then every global symbol but the
interface is made local: UAM carries a Mesa 19 GLSL compiler and nouveau backend whose symbols
would clash with switch-mesa 20.1 in the same NRO."""
import concurrent.futures, json, os, shlex, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
HOST_BUILD = os.path.join(ROOT, 'out/uam_host')
# UAM_ARM64_LINUX=<Arm GNU toolchain dir>: the same object for ARM64 Linux (the pre-loading tool, tools/aot, run under
# qemu-aarch64 on the PC), in out/uam_arm64
# UAM_HOST=1: for the PC itself (x86-64 Linux: the community's pre-loading tool), in out/uam_x86
ARM64_LINUX = os.environ.get('UAM_ARM64_LINUX')
HOST = os.environ.get('UAM_HOST')
OUT = os.path.join(ROOT, 'out/uam_x86' if HOST else 'out/uam_arm64' if ARM64_LINUX else 'out/uam_switch')
BIN = '' if HOST else ARM64_LINUX + '/bin/aarch64-none-linux-gnu-' if ARM64_LINUX else '/opt/devkitpro/devkitA64/bin/aarch64-none-elf-'
FLAGS = (['-ffunction-sections', '-fdata-sections', '-D__SWITCH__'] if HOST else
         ['-march=armv8-a+crc+crypto', '-mtune=cortex-a57'] + ([] if ARM64_LINUX else ['-mtp=soft', '-fPIE']) +
         ['-ffunction-sections', '-fdata-sections', '-D__SWITCH__'] + ([] if ARM64_LINUX else ['-I/opt/devkitpro/libnx/include']))
EXPORTS = ['gow3_uam_compile', 'gow3_uam_set_safe_sched', 'gow3_uam_set_ldg']


def cross(entry):
    args = shlex.split(entry['command'])
    tool = BIN + ('g++' if args[0] in ('c++', 'g++') else 'gcc')
    src = entry['file']
    name = os.path.basename(entry['output']).replace('/', '_')
    obj = os.path.join(OUT, name)
    keep, skip = [], 0
    for a in args[1:]:
        if skip:
            skip -= 1
            continue
        if a in ('-o', '-MQ', '-MF'):
            skip = 1
            continue
        if a in ('-MD', '-c', src) or a.startswith('-fdiagnostics-color'):
            continue
        keep.append(a)
    cmd = [tool] + keep + FLAGS + ['-c', src, '-o', obj]
    r = subprocess.run(cmd, cwd=entry['directory'], capture_output=True, text=True)
    return obj, r.returncode, r.stderr


def main():
    os.makedirs(OUT, exist_ok=True)
    entries = [e for e in json.load(open(os.path.join(HOST_BUILD, 'compile_commands.json')))
               if not e['file'].endswith('source/main.cpp')]
    # the interface, with the flags of compiler_iface.cpp
    iface = next(e for e in entries if e['file'].endswith('source/compiler_iface.cpp'))
    entries.append(dict(iface, file=os.path.join(ROOT, 'switch/uam/gow3_uam.cpp'),
                        command=iface['command'].replace(iface['file'], os.path.join(ROOT, 'switch/uam/gow3_uam.cpp'))
                        + ' -I' + os.path.join(ROOT, 'third_party/uam/source'),
                        output='gow3_uam_api.o'))
    objs, failed = [], 0
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count()) as pool:
        for obj, rc, err in pool.map(cross, entries):
            if rc:
                failed += 1
                print(f'FALHA {obj}\n{err[-2000:]}')
            else:
                objs.append(obj)
    if failed:
        sys.exit(f'{failed} arquivos falharam')
    joined = os.path.join(OUT, 'uam_joined.o')
    final = os.path.join(OUT, 'gow3_uam.o')
    # --force-group-allocation: no COMDAT groups left; otherwise the final link keeps UAM's copy of
    # a group (Mesa 19 vtables, now local) and drops switch-mesa's one of the same name
    subprocess.run([BIN + 'ld', '-r', '--force-group-allocation', '-o', joined] + objs, check=True)
    subprocess.run([BIN + 'objcopy'] + [f'--keep-global-symbol={s}' for s in EXPORTS] + [joined, final], check=True)
    print(f'{len(objs)} objetos -> {final} ({os.path.getsize(final) >> 10} KB)')


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
import sys, re, struct
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'tools/x64recomp'))

from recompiler import X64Recompiler
from iced_x86 import Decoder, DecoderOptions, FlowControl, Mnemonic
import jumptables

# jmp ip -> (targets, index_reg) for every jump table recovered by get_function_instructions
JUMP_TABLES = {}

_RANGES = None
_STARTS = None


# Bundled modules recompiled together with the game (index into boot-linked modules):
# 1 = libSceFios2.prx. libc (0) stays HLE.
RECOMPILED_MODULES = (1,)


def module_ranges():
    """FDE ranges of the recompiled bundled modules, from their .eh_frame_hdr inside the image."""
    from bootlinked import BootLinked
    import ehframe
    b = BootLinked(ROOT / 'out/boot-linked.bin')
    ranges = {}
    for mi in RECOMPILED_MODULES:
        m = b.modules[mi]
        lo, hi = m['base'], m['base'] + m['size']
        hdr = b.image.find(b'\x01\x1b\x03\x3b', lo, hi)
        if hdr >= 0:
            ranges.update({s: n for s, n in ehframe.function_ranges(b.image, hdr, 0, 0).items() if lo <= s < hi})
    return ranges


def load_code():
    """Bytes of the linked image indexed by RVA (game text and bundled modules)."""
    from bootlinked import BootLinked
    return BootLinked(ROOT / 'out/boot-linked.bin').image


def function_bounds(rva):
    """[lo, hi) of the function containing rva, from .eh_frame; heuristic window when unknown."""
    global _RANGES, _STARTS
    if _RANGES is None:
        import bisect  # noqa: F401
        from ehframe import load_game_ranges
        _RANGES = load_game_ranges(ROOT / 'out/eboot.elf')
        _RANGES.update(module_ranges())
        _STARTS = sorted(_RANGES)
    import bisect
    i = bisect.bisect_right(_STARTS, rva) - 1
    if i >= 0:
        start = _STARTS[i]
        if rva < start + _RANGES[start]:
            return start, start + _RANGES[start]
    return rva - 0x40, rva + 0x1000


def is_function_start(rva):
    function_bounds(rva)
    return rva in _RANGES


def get_function_instructions(code, rva):
    lo, hi = function_bounds(rva)
    visited = set()
    worklist = [rva]
    instructions = {}

    while worklist:
        cur_ip = worklist.pop(0)
        while cur_ip not in visited:
            if cur_ip < 0 or cur_ip >= len(code):
                break
            dec = Decoder(64, code[cur_ip:cur_ip+16], ip=cur_ip, options=DecoderOptions.NONE)
            ins = next(iter(dec), None)
            if not ins or ins.is_invalid:
                break
            visited.add(cur_ip)
            instructions[cur_ip] = ins

            fc = ins.flow_control
            if fc == FlowControl.RETURN:
                break
            elif fc == FlowControl.UNCONDITIONAL_BRANCH:
                target = ins.near_branch_target
                if lo <= target < hi:  # otherwise a tail call into another function
                    worklist.append(target)
                break
            elif fc == FlowControl.CONDITIONAL_BRANCH:
                target = ins.near_branch_target
                if lo <= target < hi:
                    worklist.append(target)
                cur_ip = ins.ip + ins.len
            elif fc == FlowControl.CALL:
                cur_ip = ins.ip + ins.len
            elif fc == FlowControl.INDIRECT_BRANCH:
                prev = [instructions[ip] for ip in sorted(instructions) if ip < ins.ip]
                jt = jumptables.detect(code, prev, ins, lo, hi)
                if jt:
                    JUMP_TABLES[ins.ip] = jt
                    worklist.extend(t for t in jt[0] if lo <= t < hi)
                break
            elif fc == FlowControl.INTERRUPT and ins.mnemonic in (Mnemonic.UD2, Mnemonic.INT3):
                break
            else:
                cur_ip = ins.ip + ins.len
            if cur_ip >= hi:
                break

    return [instructions[ip] for ip in sorted(instructions.keys())]

def main():
    elf_path = ROOT / 'out/eboot.elf'
    print(f'Loading {elf_path}...')
    with open(elf_path, 'rb') as f:
        f.seek(0x4000)
        code = f.read(0x3bd43c)

    rvas = [
        # Missing functions reported by logs / static dispatch
        0x18cf60, 0x1a13f0, 0x1a1a30, 0x1e72d0, 0x1e93a0,
        0x202bf0, 0x2384a0, 0x2384d0, 0x23da30, 0x23dc30,
        0x23ec80, 0x23ed50, 0x241070, 0x2411e0, 0x23f630,
        0x23e7a0, 0x23f350,
        # Resource controller subsystem & constructors
        0x1e87d0, 0x181320, 0x1813d0, 0x1e8900, 0x1e8c60, 0x1e9270, 0x180f40,
        0x1537f0, 0x155b60, 0x1565b0, 0x15d370, 0x17f160,
        0x1b2d80, 0x1b8cc0, 0x1bce70, 0x1c5830, 0x1c8800, 0x1dc6f0,
        0x1fab50, 0x20ad90, 0x20d820
    ]

    recomp = X64Recompiler(b'', 0)
    recomp.functions = {}  # force all CALLs to emit x64_dispatch

    all_generated_code = []
    generated_rvas = []

    for rva in rvas:
        if rva == 0x18cf60:
            f_lines = [
                f'void f_0x{rva:x}(X64Ctx *ctx) {{',
                f'L_0x{rva:x}:',
                '    uint64_t ret_addr = 0;',
                '    if (ctx->rsp >= ctx->stack_bottom && ctx->rsp + 8 <= ctx->stack_top) {',
                '        ret_addr = *(uint64_t*)ctx->rsp;',
                '        ctx->rip = ret_addr;',
                '        ctx->rsp += 8;',
                '    }',
                '    if (g_gow3_log_file) {',
                '        fprintf(g_gow3_log_file, "[HEAP] f_0x18cf60 free: heap=%p, ptr=%p (caller RIP=0x%llx)\\n",',
                '                (void*)ctx->rdi, (void*)ctx->rsi, (unsigned long long)ret_addr);',
                '        fflush(g_gow3_log_file);',
                '    }',
                '    return;',
                '}\n'
            ]
            all_generated_code.append('\n'.join(f_lines))
            generated_rvas.append(rva)
            print(f'Generated f_0x{rva:x} (HLE safe heap free wrapper)')
            continue

        ins_list = get_function_instructions(code, rva)
        if not ins_list:
            print(f'Warning: no instructions for 0x{rva:x}')
            continue
        recomp.current_func_ips = set(ins.ip for ins in ins_list)
        f_lines = [f'void f_0x{rva:x}(X64Ctx *ctx) {{']

        for ins in ins_list:
            f_lines.append(f'L_0x{ins.ip:x}:')
            if rva == 0x1e93a0 and ins.ip == 0x1e93d0:
                f_lines.append('''    switch (ctx->rcx - ctx->image_base) {
        case 0x1e93d2ULL: goto L_0x1e93d2;
        case 0x1e93fcULL: goto L_0x1e93fc;
        case 0x1e9426ULL: goto L_0x1e9426;
        case 0x1e9450ULL: goto L_0x1e9450;
        case 0x1e947aULL: goto L_0x1e947a;
        case 0x1e94a4ULL: goto L_0x1e94a4;
        case 0x1e94ceULL: goto L_0x1e94ce;
        case 0x1e94f8ULL: goto L_0x1e94f8;
        case 0x1e953aULL: goto L_0x1e953a;
        case 0x1e9564ULL: goto L_0x1e9564;
        case 0x1e958eULL: goto L_0x1e958e;
        case 0x1e95b8ULL: goto L_0x1e95b8;
        case 0x1e95e2ULL: goto L_0x1e95e2;
        case 0x1e960cULL: goto L_0x1e960c;
        case 0x1e9636ULL: goto L_0x1e9636;
        case 0x1e96aaULL: goto L_0x1e96aa;
        case 0x1e96d1ULL: goto L_0x1e96d1;
        default: goto L_0x1e970d;
    }''')
            elif rva == 0x23f630 and ins.ip == 0x23f69d:
                f_lines.append('''    switch (ctx->rbx - ctx->image_base) {
        case 0x23f69fULL: goto L_0x23f69f;
        case 0x23f6a7ULL: goto L_0x23f6a7;
        case 0x23f6adULL: goto L_0x23f6ad;
        case 0x23f6cbULL: goto L_0x23f6cb;
        case 0x23f6d6ULL: goto L_0x23f6d6;
        case 0x23f6ddULL: goto L_0x23f6dd;
        case 0x23f6e2ULL: goto L_0x23f6e2;
        default: goto L_0x23f6d6;
    }''')
            elif rva == 0x23f630 and ins.ip == 0x23f6c9:
                f_lines.append('''    switch (ctx->rcx - ctx->image_base) {
        case 0x23f6cbULL: goto L_0x23f6cb;
        case 0x23f6d6ULL: goto L_0x23f6d6;
        case 0x23f6e2ULL: goto L_0x23f6e2;
        case 0x23f6eaULL: goto L_0x23f6ea;
        case 0x23f6f0ULL: goto L_0x23f6f0;
        default: goto L_0x23f6d6;
    }''')
            else:
                for l in recomp.translate_instruction(ins):
                    f_lines.append('    ' + l)

        f_lines.append('}\n')
        all_generated_code.append('\n'.join(f_lines))
        generated_rvas.append(rva)
        print(f'Generated f_0x{rva:x} ({len(ins_list)} instructions)')

    # 1. Update switch/source/recompiled_extra.c
    extra_path = ROOT / 'switch/source/recompiled_extra.c'
    with open(extra_path, 'r', encoding='utf-8') as f:
        extra_content = f.read()

    # Truncate at /* Newly Recompiled Functions */ if present
    marker = '/* Newly Recompiled Functions */'
    if marker in extra_content:
        extra_content = extra_content[:extra_content.find(marker)].rstrip() + '\n\n'

    # Remove any existing forward declarations for generated_rvas at the top
    for rva in generated_rvas:
        decl = f'void f_0x{rva:x}(X64Ctx *ctx);\n'
        extra_content = extra_content.replace(decl, '')

    # Insert forward declarations after #include "runtime/x64ctx.h"
    fwd_decls = '\n'.join(f'void f_0x{rva:x}(X64Ctx *ctx);' for rva in generated_rvas) + '\n'
    inc_pos = extra_content.find('#include "runtime/x64ctx.h"')
    if inc_pos != -1:
        end_inc = extra_content.find('\n', inc_pos) + 1
        extra_content = extra_content[:end_inc] + fwd_decls + extra_content[end_inc:]

    new_impls = '\n\n'.join(all_generated_code)
    extra_content = extra_content.rstrip() + '\n\n/* Newly Recompiled Functions */\n' + new_impls + '\n'

    with open(extra_path, 'w', encoding='utf-8') as f:
        f.write(extra_content)
    print(f'Updated {extra_path} with {len(generated_rvas)} functions.')

    # 2. Update switch/source/recompiled_startup.c
    startup_path = ROOT / 'switch/source/recompiled_startup.c'
    with open(startup_path, 'r', encoding='utf-8') as f:
        startup_content = f.read()

    # Remove any existing forward declarations for generated_rvas
    for rva in generated_rvas:
        decl = f'void f_0x{rva:x}(X64Ctx *ctx);\n'
        startup_content = startup_content.replace(decl, '')

    # Insert clean forward declarations after #include "runtime/x64ctx.h"
    inc_pos = startup_content.find('#include "runtime/x64ctx.h"')
    if inc_pos != -1:
        end_inc = startup_content.find('\n', inc_pos) + 1
        startup_content = startup_content[:end_inc] + fwd_decls + startup_content[end_inc:]

    # Parse existing entries in g_x64_dispatch_table
    tbl_match = re.search(r'const X64DispatchEntry g_x64_dispatch_table\[\] = \{(.*?)\};', startup_content, re.DOTALL)
    if not tbl_match:
        print('Error: g_x64_dispatch_table not found in startup!')
        sys.exit(1)

    table_body = tbl_match.group(1)
    existing_entries = re.findall(r'\{\s*(0x[0-9a-fA-F]+)ULL\s*,\s*(f_0x[0-9a-fA-F]+)\s*\}', table_body)
    
    entry_dict = {int(rva, 16): fn for rva, fn in existing_entries}
    for rva in generated_rvas:
        entry_dict[rva] = f'f_0x{rva:x}'

    # Sort strictly by RVA ascending
    sorted_rvas = sorted(entry_dict.keys())
    new_table_entries = '\n'.join(f'    {{ 0x{rva:x}ULL, {entry_dict[rva]} }},' for rva in sorted_rvas)
    new_table_str = f'const X64DispatchEntry g_x64_dispatch_table[] = {{\n{new_table_entries}\n}};'

    startup_content = startup_content[:tbl_match.start()] + new_table_str + startup_content[tbl_match.end():]

    with open(startup_path, 'w', encoding='utf-8') as f:
        f.write(startup_content)
    print(f'Updated {startup_path} with {len(sorted_rvas)} sorted dispatch entries.')
    print('Done!')

if __name__ == '__main__':
    main()

# SPDX-License-Identifier: GPL-2.0-or-later
"""Exact function ranges from the ELF unwind tables (.eh_frame_hdr / .eh_frame).

Every function compiled with unwind info has an FDE giving [pc_begin, pc_begin + pc_range).
Those ranges are far more reliable than control-flow heuristics for deciding where a function
ends (large functions, shared epilogues, tail calls into neighbours).
"""
import struct

DW_EH_PE_absptr, DW_EH_PE_udata4, DW_EH_PE_sdata4, DW_EH_PE_udata8, DW_EH_PE_sdata8 = 0x00, 0x03, 0x0b, 0x04, 0x0c
DW_EH_PE_pcrel, DW_EH_PE_datarel = 0x10, 0x30


def _uleb(data, off):
    result = shift = 0
    while True:
        b = data[off]
        off += 1
        result |= (b & 0x7f) << shift
        shift += 7
        if not b & 0x80:
            return result, off


def _read_enc(data, off, enc, vaddr_of, datarel=0):
    """Read an encoded pointer at file-relative `off`; vaddr_of(off) maps it to a virtual address."""
    if enc == 0xff:
        return None, off
    fmt = enc & 0x0f
    if fmt in (DW_EH_PE_absptr, DW_EH_PE_udata8):
        val, size = struct.unpack_from('<Q', data, off)[0], 8
    elif fmt == DW_EH_PE_sdata8:
        val, size = struct.unpack_from('<q', data, off)[0], 8
    elif fmt == DW_EH_PE_udata4:
        val, size = struct.unpack_from('<I', data, off)[0], 4
    elif fmt == DW_EH_PE_sdata4:
        val, size = struct.unpack_from('<i', data, off)[0], 4
    else:
        raise ValueError(f'unsupported pointer encoding 0x{enc:x}')
    app = enc & 0x70
    if app == DW_EH_PE_pcrel:
        val += vaddr_of(off)
    elif app == DW_EH_PE_datarel:
        val += datarel
    return val & 0xffffffffffffffff, off + size


def function_ranges(elf_bytes, eh_hdr_vaddr, seg_vaddr, seg_offset):
    """{start: size} for every FDE. Addresses are virtual (== RVA for this image)."""
    def off_of(vaddr):
        return vaddr - seg_vaddr + seg_offset

    def vaddr_of(off):
        return off - seg_offset + seg_vaddr

    data = elf_bytes
    hdr = off_of(eh_hdr_vaddr)
    version, frame_enc, count_enc, table_enc = data[hdr:hdr + 4]
    if version != 1:
        raise ValueError('unknown eh_frame_hdr version')
    off = hdr + 4
    _, off = _read_enc(data, off, frame_enc, vaddr_of)
    count, off = _read_enc(data, off, count_enc, vaddr_of)
    ranges = {}
    cie_cache = {}
    for _ in range(count):
        _, off = _read_enc(data, off, table_enc, vaddr_of, datarel=eh_hdr_vaddr)
        fde_vaddr, off = _read_enc(data, off, table_enc, vaddr_of, datarel=eh_hdr_vaddr)
        fde = off_of(fde_vaddr)
        length = struct.unpack_from('<I', data, fde)[0]
        if length in (0, 0xffffffff):
            continue
        cie_ptr_off = fde + 4
        cie = cie_ptr_off - struct.unpack_from('<I', data, cie_ptr_off)[0]
        enc = cie_cache.get(cie)
        if enc is None:
            enc = _cie_fde_encoding(data, cie)
            cie_cache[cie] = enc
        pc_begin, p = _read_enc(data, fde + 8, enc, vaddr_of)
        pc_range, _ = _read_enc(data, p, enc & 0x0f, vaddr_of)
        ranges[pc_begin] = pc_range
    return ranges


def _cie_fde_encoding(data, cie):
    """FDE pointer encoding from the CIE augmentation string ('zR...')."""
    p = cie + 8  # length (4) + CIE id (4)
    version = data[p]
    p += 1
    aug_end = data.index(b'\0', p)
    aug = data[p:aug_end].decode()
    p = aug_end + 1
    _, p = _uleb(data, p)            # code alignment
    _, p = _uleb(data, p)            # data alignment (sleb, length is what matters)
    if version == 1:
        p += 1                       # return address register
    else:
        _, p = _uleb(data, p)
    enc = DW_EH_PE_absptr
    if aug.startswith('z'):
        _, p = _uleb(data, p)        # augmentation data length
        for ch in aug[1:]:
            if ch == 'R':
                enc = data[p]
                p += 1
            elif ch == 'P':
                penc = data[p]
                p += 1
                p += {0x00: 8, 0x03: 4, 0x0b: 4, 0x04: 8, 0x0c: 8}[penc & 0x0f]
            elif ch == 'L':
                p += 1
    return enc


def load_game_ranges(elf_path):
    """Function ranges for out/eboot.elf (PS4 ELF with a GNU_EH_FRAME program header)."""
    data = open(elf_path, 'rb').read()
    phoff, = struct.unpack_from('<Q', data, 0x20)
    phentsize, phnum = struct.unpack_from('<HH', data, 0x36)
    eh_hdr = None
    loads = []
    for i in range(phnum):
        p_type, p_flags, p_offset, p_vaddr, _, p_filesz, _, _ = struct.unpack_from('<IIQQQQQQ', data, phoff + i * phentsize)
        if p_type == 0x6474e550:
            eh_hdr = p_vaddr
        elif p_type == 1:
            loads.append((p_vaddr, p_offset, p_filesz))
    if eh_hdr is None:
        return {}
    seg = next(l for l in loads if l[0] <= eh_hdr < l[0] + l[2])
    return function_ranges(data, eh_hdr, seg[0], seg[1])


if __name__ == '__main__':
    import sys
    r = load_game_ranges(sys.argv[1])
    print(len(r), 'funcoes;', 'maior:', hex(max(r.values())) if r else '-')
    for a in sys.argv[2:]:
        a = int(a, 16)
        hits = [(s, n) for s, n in r.items() if s <= a < s + n]
        print(hex(a), '->', [(hex(s), hex(n)) for s, n in hits])

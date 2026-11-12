#!/usr/bin/env python3
"""Read-only ELF analysis aid. Keep target Steam binaries outside this checkout.

Requires pyelftools and capstone. Addresses printed are module-relative virtual
addresses, never file offsets. This tool does not load or execute the target.
"""
import argparse
import bisect
import io
import struct
from pathlib import Path

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from elftools.elf.elffile import ELFFile


class Module:
    def __init__(self, path):
        self.data = Path(path).read_bytes()
        self.elf = ELFFile(io.BytesIO(self.data))
        self.loads = [p for p in self.elf.iter_segments() if p['p_type'] == 'PT_LOAD']
        self.relocs = {}
        for name in ('.rela.dyn', '.rela.plt'):
            sec = self.elf.get_section_by_name(name)
            if sec:
                for r in sec.iter_relocations():
                    if r['r_info_type'] == 8:
                        self.relocs[r['r_offset']] = r['r_addend']
        hdr = self.elf.get_section_by_name('.eh_frame_hdr')
        self.functions = []
        if hdr:
            b = hdr.data()
            if b[:4] == b'\x01\x1b\x03\x3b':
                n = struct.unpack_from('<I', b, 8)[0]
                self.functions = [hdr['sh_addr'] + struct.unpack_from('<i', b, 12 + i * 8)[0] for i in range(n)]
        self.disassembler = Cs(CS_ARCH_X86, CS_MODE_64)
        self.disassembler.detail = True

    def offset(self, va):
        for p in self.loads:
            if p['p_vaddr'] <= va < p['p_vaddr'] + p['p_filesz']:
                return p['p_offset'] + va - p['p_vaddr']
        raise ValueError(f'unmapped RVA {va:#x}')

    def bytes(self, va, size):
        off = self.offset(va)
        return self.data[off:off + size]

    def pointer(self, va):
        return self.relocs.get(va, struct.unpack('<Q', self.bytes(va, 8))[0])

    def find(self, value):
        for p in self.loads:
            start, end = p['p_offset'], p['p_offset'] + p['p_filesz']
            at = self.data.find(value, start, end)
            while at >= 0:
                yield p['p_vaddr'] + at - start
                at = self.data.find(value, at + 1, end)

    def refs(self, va):
        return sorted({r for r, v in self.relocs.items() if v == va} | set(self.find(struct.pack('<Q', va))))

    def function(self, va):
        i = bisect.bisect_right(self.functions, va) - 1
        return self.functions[i] if i >= 0 else va

    def disasm(self, va, size=256):
        for ins in self.disassembler.disasm(self.bytes(va, size), va):
            print(f'{ins.address:09x}  {ins.bytes.hex():24s} {ins.mnemonic:8s} {ins.op_str}')

    def rtti(self, name, slots=20):
        for s in self.find(name.encode() + b'\0'):
            print(f'name {s:#x}')
            for ref in self.refs(s):
                ti = ref - 8
                print(f'  typeinfo candidate {ti:#x}')
                for vr in self.refs(ti):
                    if self.pointer(vr - 8) != 0:
                        continue
                    vt = vr + 8
                    print(f'    vtable {vt:#x}')
                    for i in range(slots):
                        print(f'      {i:2d}: {self.pointer(vt + i*8):#x}')


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('binary')
    p.add_argument('--rtti')
    p.add_argument('--string')
    p.add_argument('--disasm', type=lambda s: int(s, 0))
    p.add_argument('--size', type=lambda s: int(s, 0), default=256)
    p.add_argument('--slots', type=int, default=20)
    args = p.parse_args()
    m = Module(args.binary)
    if args.rtti:
        m.rtti(args.rtti, args.slots)
    if args.string:
        for a in m.find(args.string.encode()):
            print(hex(a), 'pointer refs:', ', '.join(hex(r) for r in m.refs(a)))
    if args.disasm is not None:
        print('function:', hex(m.function(args.disasm)))
        m.disasm(args.disasm, args.size)

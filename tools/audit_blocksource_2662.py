#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only AND MIT
"""Read-only 1.26.62 Android BlockSource vtable audit. Does not call game code.

Supply your own legally obtained libminecraftpe.so. Never copy the binary into
this repository. A vtable entry or disassembly is not proof of a C++ method ABI.
"""
import argparse
import hashlib
import importlib.util
from pathlib import Path

EXPECTED_SHA256 = '4de40e1dcbbca6d4773af57fa6753afd991b95878bc5d51dcceaebf0d65283d8'
VTABLE = 0x13D6E328
EXPECTED = {2: 0x10371934, 54: 0x10373C18, 55: 0x10373BB8}
# Leads from comparing the 26.60 interface with observable 26.62 machine code.
# Not verified Android signatures. Never bind game calls based on these values.
LEADS = {15: 0x10370F50, 17: 0x10371208, 21: 0x10377020,
         22: 0x1037767C, 23: 0x10377E04, 24: 0x103787BC}
OBSERVATIONS = {
    0x10371294: 0xF9403D08,  # load virtual offset 0x78 (slot 15)
    0x10377698: 0xF9400028,  # load from x1
    0x103776A0: 0xF9000428,  # store at x1+8
    0x103776A4: 0xB40000A5,  # branch on null x5
    0x10377760: 0xAA0203F6,  # preserve x2
    0x1037777C: 0xF9001FE5,  # preserve x5
    0x10377780: 0xF90004A8,  # store at x5+8
    0x0FA51648: 0xF9405908,  # load virtual offset 0xb0
    0x0FA51660: 0xAA1F03E5,  # x5 = null
    0x0FA51664: 0xD63F0100,  # indirect call through x8
    0x0FA516B8: 0x9100614A,  # advance by 24 bytes
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('library', type=Path)
    parser.add_argument('--leads', action='store_true',
                        help='include candidate disassembly (investigation only)')
    args = parser.parse_args()
    digest = hashlib.file_digest(args.library.open('rb'), 'sha256').hexdigest()
    if digest != EXPECTED_SHA256:
        parser.error('binary does not match audited 1.26.62 SHA-256; refusing')
    spec = importlib.util.spec_from_file_location('bedrock_re', Path(__file__).with_name('re_bedrock_arm64.py'))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    elf = mod.Elf64Image(args.library)
    try:
        for slot, expected in EXPECTED.items():
            if elf.read_ptr(VTABLE + 8 * slot) != expected:
                raise ValueError(f'vtable anchor {slot} mismatch; refusing')
        for slot, expected in LEADS.items():
            if elf.read_ptr(VTABLE + 8 * slot) != expected:
                raise ValueError(f'investigation slot {slot} mismatch; refusing')
        for address, expected in OBSERVATIONS.items():
            if elf.read_u32(address) != expected:
                raise ValueError(f'investigation instruction {address:#x} mismatch; refusing')
        print(f'1.26.62 SHA256 {digest}; candidate vtable RVA 0x{VTABLE:x}')
        print('Anchors 2/getBlock, 54/solid thunk, 55/solid impl match prior audit.')
        print('Other slots below are UNIDENTIFIED; no ABI or shape provider established.')
        for slot in range(67):
            address = elf.read_ptr(VTABLE + 8 * slot)
            if not address or not elf.is_exec_va(address):
                print(f'{slot:2d}: non-executable or null')
                continue
            print(f'{slot:2d}: RVA 0x{address:x}')
            for line in elf.disasm(address, 4):
                print('    ' + line)
        if args.leads:
            for label, address, count in (
                ('slot 15 chunk-like check', LEADS[15], 20),
                ('slot 17 chunk-region-like check', LEADS[17], 60),
                ('slot 22 vector-like wrapper', LEADS[22], 34),
                ('slot 22 worker', 0x10377734, 110),
                ('slot 22 possible virtual call site', 0x0FA51644, 62),
            ):
                print(f'\nUNVERIFIED {label}:')
                print('\n'.join(elf.disasm(address, count)))
    finally:
        elf.close()

if __name__ == '__main__':
    main()

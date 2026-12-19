#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only AND MIT
"""Read-only audit of the user-supplied 26.70 arm64 libraries; no game calls."""
import argparse
import hashlib
import importlib.util
import re
import subprocess
from pathlib import Path

MC_SHA = '4058988bd6af48371201d46ef54795a495f44d33b9bc87a00223654f89072c26'
FMOD_SHA = '01814b5cc4dd17f730c18af12bade4071fc1dd033c4dbc603eb6b2c6798b47da'
GROUPS = ('kClientUpdatePatterns', 'kGetLocalPlayerPatterns',
          'kGetRegionPatterns', 'kBlockSolidPatterns')


def check_file(path, expected):
    with path.open('rb') as f:
        digest = hashlib.file_digest(f, 'sha256').hexdigest()
    if digest != expected:
        raise ValueError(f'{path.name}: SHA-256 mismatch; refusing')


def patterns(header, name):
    match = re.search(r'\b' + name + r'\[\]\s*=\s*\{(.*?)\};', header, re.S)
    if not match:
        raise ValueError(f'pattern group missing: {name}')
    body = re.sub(r'//[^\n]*', '', match.group(1))
    return [''.join(re.findall(r'"(.*?)"', item)).split()
            for item in body.split(',') if '"' in item]


def matches(raw, toks):
    if raw is None or len(raw) != len(toks):
        return False
    for byte, token in zip(raw, toks):
        if token == '?':
            continue
        if len(token) != 2:
            raise ValueError(f'invalid pattern token {token!r}')
        for nibble, expected in zip(f'{byte:02X}', token.upper()):
            if expected != '?' and nibble != expected:
                return False
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('minecraft', type=Path)
    parser.add_argument('fmod', type=Path)
    args = parser.parse_args()
    check_file(args.minecraft, MC_SHA)
    check_file(args.fmod, FMOD_SHA)
    spec = importlib.util.spec_from_file_location('bedrock_re', Path(__file__).with_name('re_bedrock_arm64.py'))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    elf = mod.Elf64Image(args.minecraft)
    try:
        header = (Path(__file__).parent.parent / 'newer-support/BedrockNewerSupport.hpp').read_text()
        for group in GROUPS:
            for i, toks in enumerate(patterns(header, group)):
                # Coarse scan first, then apply the actual nibble masks. Refuse
                # truncated candidate sets rather than reporting false uniqueness.
                coarse = ' '.join('?' if '?' in t else t for t in toks)
                total, hits = elf.scan_ida_pattern(coarse, max_hits=256)
                if total > len(hits):
                    raise ValueError(f'{group}[{i}]: candidate set truncated')
                actual = [x for x in hits if matches(elf.read_bytes(x, len(toks)), toks)]
                print(f'{group}[{i}] hits={len(actual)} rvas={[hex(x) for x in actual]}')
        refs = elf.build_ptr_index({0x90ae44c, 0x90b28e4, 0x90b297c, 0xfca1bf8})
        for addr, found in sorted(refs.items()):
            print(f'pointer refs {addr:#x}: {[hex(x) for x in found]}')
        for addr, count in ((0x90ae44c, 18), (0x90b28e4, 16),
                            (0x90b297c, 16), (0xfca1bf8, 6)):
            print(f'\nRVA {addr:#x}:')
            print('\n'.join(elf.disasm(addr, count)))
    finally:
        elf.close()
    fmod = mod.Elf64Image(args.fmod)
    try:
        # Byte observations only: the 2.03.15 getter writes 0x00020315, the
        # DSP copy is 216 bytes, and a separate plugin path compares to 110.
        for address, word in {0x114710: 0x528062A8, 0x114714: 0x72A00048,
                              0x1316CC: 0x52801B02, 0x131174: 0x7101B91F}.items():
            if fmod.read_u32(address) != word:
                raise ValueError(f'FMOD observation mismatch at {address:#x}')
        text = subprocess.check_output(['readelf', '-Ws', str(args.fmod)], text=True)
        exports = set(re.findall(r'\b(_ZN4FMOD\w+|FMOD_\w+)\s*$', text, re.M))
        audio_dir = Path(__file__).parent.parent / 'src/audio'
        names = set()
        for cpp in audio_dir.glob('*.cpp'):
            names.update(re.findall(r'"(_ZN4FMOD[^"\s]+|FMOD_[^"\s]+)"', cpp.read_text()))
        missing = sorted(names - exports)
        print(f'\nFMOD named source exports: {len(names)-len(missing)}/{len(names)} present; missing={missing}')
        if missing:
            raise ValueError('FMOD source exports missing')
        for address, count in ((0x1146ac, 35), (0x13112c, 25), (0x1316c4, 9)):
            print(f'\nFMOD RVA {address:#x}:')
            print('\n'.join(fmod.disasm(address, count)))
    finally:
        fmod.close()
    print('Export names and static layout evidence do not establish runtime callback behavior.')

if __name__ == '__main__':
    main()

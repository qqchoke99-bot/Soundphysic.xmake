#!/usr/bin/env python3
"""Comprehensive static AArch64 ELF64 audit of Minecraft Bedrock 26.62 libraries.

Tests every SPZR Newer Support (26.60) signature, anchor, vtable slot, struct
offset, ELF flag, and FMOD ABI contract verbatim against the 26.62 binaries,
and independently resolves ground-truth 26.62 addresses/disassemblies.
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import mmap
import os
import re
import struct
import subprocess
import sys
import zipfile
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

try:
    from capstone import CS_ARCH_ARM64, CS_MODE_ARM, Cs
except ImportError:
    Cs = None  # type: ignore

# Reuse MediaFire resolver from re_bedrock_arm64.py
sys.path.insert(0, str(Path(__file__).resolve().parent))
from re_bedrock_arm64 import resolve_mediafire_direct_url, UA  # noqa: E402


# Exact SPZR FMOD symbols across all 4 audio modules
SPZR_FMOD_SYMBOLS = [
    # FmodSourceTap.cpp
    "_ZN4FMOD6System9playSoundEPNS_5SoundEPNS_12ChannelGroupEbPPNS_7ChannelE",
    "_ZN4FMOD14ChannelControl7getModeEPj",
    "_ZN4FMOD5Sound7getNameEPci",
    "_ZN4FMOD14ChannelControl15set3DAttributesEPK11FMOD_VECTORS3_",
    "_ZN4FMOD6System23set3DListenerAttributesEiPK11FMOD_VECTORS3_S3_S3_",
    # FmodMasterEfxBridge.cpp
    "_ZN4FMOD6System21getMasterChannelGroupEPPNS_12ChannelGroupE",
    "_ZN4FMOD6System17getSoftwareFormatEPiP16FMOD_SPEAKERMODES1_",
    "_ZN4FMOD6System9createDSPEPK20FMOD_DSP_DESCRIPTIONPPNS_3DSPE",
    "_ZN4FMOD6System7lockDSPEv",
    "_ZN4FMOD6System9unlockDSPEv",
    "_ZN4FMOD14ChannelControl6addDSPEiPNS_3DSPE",
    "_ZN4FMOD14ChannelControl9removeDSPEPNS_3DSPE",
    "_ZN4FMOD3DSP9setBypassEb",
    "_ZN4FMOD3DSP9setActiveEb",
    "_ZN4FMOD3DSP7releaseEv",
    # FmodSourceOcclusion.cpp / FmodChannelTap.cpp
    "_ZN4FMOD14ChannelControl9isPlayingEPb",
    "_ZN4FMOD14ChannelControl8getPitchEPf",
    "_ZN4FMOD14ChannelControl8setPitchEf",
    "_ZN4FMOD14ChannelControl15get3DAttributesEP11FMOD_VECTORS2_",
    "_ZN4FMOD3DSP11setUserDataEPv",
    "_ZN4FMOD3DSP11getUserDataEPPv",
]

# Exact patterns from newer-support/BedrockNewerSupport.hpp
NS2660_CLIENT_UPDATE = [
    "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 03 00 91 ? ? ? D1 5? D0 3B D5 F3 03 00 AA F4 03 01 2A "
    "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9",
    "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 03 00 91 ? ? ? D1 5? D0 3B D5 F3 03 00 AA F4 03 01 2A "
    "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9",
    "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 03 00 91 ? ? ? D1 5? D0 3B D5 F3 03 00 AA F4 03 01 2A "
    "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9",
    "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 03 00 91 ? ? ? D1 57 D0 3B D5 F3 03 00 AA F4 03 01 2A "
    "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9",
    "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 03 00 91 ? ? ? D1 5? D0 3B D5 F3 03 00 AA F4 03 01 2A "
    "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9",
    "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 03 00 91 ? ? ? D1 5? D0 3B D5 F3 03 00 AA F4 03 01 2A "
    "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9",
]

NS2660_GET_LOCAL_PLAYER = [
    "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 53 D0 3B D5 E8 03 00 AA "
    "? ? ? 91 ? ? ? F9 ? ? ? 91 ? ? ? F8 ? ? ? 95 ? ? ? 91 ? ? ? 95 "
    "? ? ? 36 ? ? ? 91 ? ? ? 52 ? ? ? 94",
    "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 5? D0 3B D5 E8 03 00 AA "
    "? ? ? 91 ? ? ? F9 ? ? ? 91 ? ? ? F8 ? ? ? 9? ? ? ? 91 ? ? ? 9? "
    "A0 00 00 36 ? ? ? 91 21 00 80 52 ? ? ? 94 02 00 00 14 E0 03 1F AA",
]

NS2660_GET_REGION = [
    "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 5? D0 3B D5 E8 03 00 AA "
    "? ? ? 91 ? ? ? F9 ? ? ? 91 ? ? ? F8 ? ? ? 9? ? ? ? 91 ? ? ? 9? "
    "A0 01 00 36 ? ? ? 91 21 00 80 52 ? ? ? 9? 20 01 00 B4 "
    "? ? ? F9 ? ? ? F8 ? ? ? EB ? ? ? 54 ? ? ? A9 ? ? ? F9 ? ? ? 91 ? ? ? 15",
    "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 5? D0 3B D5 E8 03 00 AA "
    "? ? ? 91 ? ? ? F9 ? ? ? 91 ? ? ? F8 ? ? ? 9? ? ? ? 91 ? ? ? 9? "
    "? ? ? 36 ? ? ? 91 21 00 80 52 ? ? ? 9? ? ? ? B4 "
    "? ? ? F9 ? ? ? F8 ? ? ? EB ? ? ? 54 ? ? ? A9 ? ? ? F9 ? ? ? 91 ? ? ? 1?",
]

NS2660_BLOCK_SOLID = [
    "? ? 40 F9 ? ? 40 B9 ? ? 40 29 ? ? ? F9 E1 03 08 2A ? 0? 1F D6",
    "? ? ? F9 ? ? ? B9 ? ? ? 29 ? ? ? F9 E1 03 08 2A",
    "? 00 40 F9 21 08 40 29 23 08 40 B9 ? ? ? F9 ? 0? 1F D6",
    "21 08 40 29 23 08 40 B9 ? 00 40 F9 ? ? ? F9 ? 0? 1F D6",
]


def download_zip(page_url: str, dest: Path) -> Dict[str, Any]:
    direct = resolve_mediafire_direct_url(page_url)
    print(f"[dl] {page_url} -> {dest.name} (host={direct.split('/')[2]})", flush=True)
    dest.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        ["curl", "-fsSL", "--retry", "4", "--retry-delay", "3", "-A", UA, "-o", str(dest), direct],
        check=True,
    )
    h = hashlib.sha256()
    with dest.open("rb") as f:
        for chunk in iter(lambda: f.read(4 * 1024 * 1024), b""):
            h.update(chunk)
    return {"name": dest.name, "size": dest.stat().st_size, "sha256": h.hexdigest()}


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(4 * 1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


class Elf64:
    PT_LOAD = 1
    PT_DYNAMIC = 2
    PT_NOTE = 4
    PT_GNU_RELRO = 0x6474E552
    PF_X = 1
    PF_W = 2
    PF_R = 4
    SHT_RELA = 4
    SHT_DYNSYM = 11
    SHT_RELR = 19
    R_AARCH64_RELATIVE = 1027

    def __init__(self, path: Path) -> None:
        self.path = path
        self.size = path.stat().st_size
        self.fh = path.open("rb")
        self.mm = mmap.mmap(self.fh.fileno(), 0, access=mmap.ACCESS_READ)
        hdr = self.mm[:64]
        assert hdr[:4] == b"\x7fELF", f"Not ELF: {path}"
        self.ei_class = hdr[4]
        self.ei_data = hdr[5]
        assert self.ei_class == 2 and self.ei_data == 1, f"Not ELF64 LE: class={self.ei_class}"
        (
            self.e_type,
            self.e_machine,
            _ver,
            self.e_entry,
            self.e_phoff,
            self.e_shoff,
            self.e_flags,
            _ehsize,
            self.e_phentsize,
            self.e_phnum,
            self.e_shentsize,
            self.e_shnum,
            self.e_shstrndx,
        ) = struct.unpack_from("<HHIQQQIHHHHHH", hdr, 16)

        self.loads: List[Dict[str, Any]] = []
        self.exec_loads: List[Dict[str, Any]] = []
        self.dyn_vaddr = 0
        self.dyn_filesz = 0
        self.notes: List[Tuple[int, int, int]] = []
        for i in range(self.e_phnum):
            off = self.e_phoff + i * self.e_phentsize
            p_type, p_flags, p_offset, p_vaddr, _paddr, p_filesz, p_memsz, p_align = (
                struct.unpack_from("<IIQQQQQQ", self.mm, off)
            )
            if p_type == self.PT_LOAD:
                seg = {
                    "offset": p_offset,
                    "vaddr": p_vaddr,
                    "filesz": p_filesz,
                    "memsz": p_memsz,
                    "flags": p_flags,
                    "flags_str": (
                        ("R" if p_flags & 4 else "-")
                        + ("W" if p_flags & 2 else "-")
                        + ("X" if p_flags & 1 else "-")
                    ),
                    "align": p_align,
                }
                self.loads.append(seg)
                if p_flags & self.PF_X:
                    self.exec_loads.append(seg)
            elif p_type == self.PT_DYNAMIC:
                self.dyn_vaddr = p_vaddr
                self.dyn_filesz = p_filesz
            elif p_type == self.PT_NOTE:
                self.notes.append((p_offset, p_filesz, p_vaddr))

        self.sections: List[Dict[str, Any]] = []
        shstr = b""
        if self.e_shoff and self.e_shnum and self.e_shstrndx < self.e_shnum:
            so = self.e_shoff + self.e_shstrndx * self.e_shentsize
            _, _, _, _, sh_off, sh_sz, _, _, _, _ = struct.unpack_from("<IIQQQQIIQQ", self.mm, so)
            shstr = self.mm[sh_off : sh_off + sh_sz]
        for i in range(self.e_shnum):
            so = self.e_shoff + i * self.e_shentsize
            (
                sh_name,
                sh_type,
                sh_flags,
                sh_addr,
                sh_offset,
                sh_size,
                sh_link,
                sh_info,
                sh_addralign,
                sh_entsize,
            ) = struct.unpack_from("<IIQQQQIIQQ", self.mm, so)
            nm = ""
            if sh_name < len(shstr):
                end = shstr.find(b"\x00", sh_name)
                nm = shstr[sh_name : (end if end >= 0 else len(shstr))].decode("utf-8", "replace")
            self.sections.append(
                {
                    "name": nm,
                    "type": sh_type,
                    "flags": sh_flags,
                    "addr": sh_addr,
                    "offset": sh_offset,
                    "size": sh_size,
                    "link": sh_link,
                    "entsize": sh_entsize,
                }
            )

        self.cs = Cs(CS_ARCH_ARM64, CS_MODE_ARM) if (Cs and self.e_machine == 183) else None
        self.rel_map: Dict[int, int] = {}
        self.rela_count = 0
        self.relr_count = 0
        self.dyn_tags: Dict[int, List[int]] = {}
        self._parse_dynamic()

    def close(self) -> None:
        self.mm.close()
        self.fh.close()

    def va_to_off(self, va: int) -> Optional[int]:
        for s in self.loads:
            if s["vaddr"] <= va < s["vaddr"] + s["filesz"]:
                return s["offset"] + (va - s["vaddr"])
        return None

    def is_exec_va(self, va: int) -> bool:
        for s in self.exec_loads:
            if s["vaddr"] <= va < s["vaddr"] + s["filesz"]:
                return True
        return False

    def read(self, va: int, n: int) -> Optional[bytes]:
        off = self.va_to_off(va)
        if off is None or off + n > self.size:
            return None
        return self.mm[off : off + n]

    def read_u32(self, va: int) -> Optional[int]:
        b = self.read(va, 4)
        return struct.unpack_from("<I", b, 0)[0] if b else None

    def read_ptr(self, va: int) -> Optional[int]:
        if va in self.rel_map:
            return self.rel_map[va]
        b = self.read(va, 8)
        if not b:
            return None
        return struct.unpack_from("<Q", b, 0)[0]

    def _parse_dynamic(self) -> None:
        if not self.dyn_vaddr:
            return
        doff = self.va_to_off(self.dyn_vaddr)
        if doff is None:
            return
        for pos in range(doff, doff + self.dyn_filesz, 16):
            tag, val = struct.unpack_from("<qQ", self.mm, pos)
            if tag == 0:
                break
            self.dyn_tags.setdefault(tag, []).append(val)

    def load_relocations(self) -> None:
        # 1) DT_RELA (7, 8, 9) or SHT_RELA
        rela_va = (self.dyn_tags.get(7) or [0])[0]
        rela_sz = (self.dyn_tags.get(8) or [0])[0]
        if rela_va and rela_sz:
            roff = self.va_to_off(rela_va)
            if roff is not None:
                mv = memoryview(self.mm)[roff : roff + rela_sz]
                for p in range(0, len(mv) - 23, 24):
                    r_off, r_info, r_add = struct.unpack_from("<QQq", mv, p)
                    if (r_info & 0xFFFFFFFF) == self.R_AARCH64_RELATIVE:
                        self.rel_map[r_off] = r_add & 0xFFFFFFFFFFFFFFFF
                        self.rela_count += 1
        # 2) DT_RELR (36, 35) or SHT_RELR — decode relative packed relocations!
        relr_va = (self.dyn_tags.get(36) or [0])[0]
        relr_sz = (self.dyn_tags.get(35) or [0])[0]
        if relr_va and relr_sz:
            roff = self.va_to_off(relr_va)
            if roff is not None:
                where = 0
                for p in range(roff, roff + relr_sz, 8):
                    entry = struct.unpack_from("<Q", self.mm, p)[0]
                    if (entry & 1) == 0:
                        where = entry
                        fo = self.va_to_off(where)
                        if fo is not None:
                            self.rel_map[where] = struct.unpack_from("<Q", self.mm, fo)[0]
                            self.relr_count += 1
                        where += 8
                    else:
                        b = entry >> 1
                        i = 0
                        while b:
                            if b & 1:
                                addr = where + i * 8
                                fo = self.va_to_off(addr)
                                if fo is not None:
                                    self.rel_map[addr] = struct.unpack_from("<Q", self.mm, fo)[0]
                                    self.relr_count += 1
                            b >>= 1
                            i += 1
                        where += 63 * 8
        # 3) DT_ANDROID_RELA (0x6000000F, 0x60000010) APS2 packed relocations
        arela_va = (self.dyn_tags.get(0x6000000F) or [0])[0]
        arela_sz = (self.dyn_tags.get(0x60000010) or [0])[0]
        if arela_va and arela_sz:
            roff = self.va_to_off(arela_va)
            if roff is not None and self.mm[roff : roff + 4] == b"APS2":
                end = roff + arela_sz
                p = roff + 4

                def sleb() -> int:
                    nonlocal p
                    res = 0
                    sh = 0
                    while True:
                        b = self.mm[p]
                        p += 1
                        res |= (b & 0x7F) << sh
                        sh += 7
                        if not (b & 0x80):
                            if b & 0x40:
                                res -= 1 << sh
                            return res

                rem = sleb()
                r_off = sleb()
                r_info = 0
                r_add = 0
                while rem > 0 and p < end:
                    cnt = sleb()
                    flags = sleb()
                    off_delta = sleb() if (flags & 8) else 0
                    if flags & 2:
                        r_info = sleb()
                    if (flags & 4) and (flags & 1):
                        r_add += sleb()
                    elif not (flags & 4):
                        r_add = 0
                    for _ in range(cnt):
                        r_off += off_delta if (flags & 8) else sleb()
                        if not (flags & 2):
                            r_info = sleb()
                        if (flags & 4) and not (flags & 1):
                            r_add += sleb()
                        if (r_info & 0xFFFFFFFF) == self.R_AARCH64_RELATIVE:
                            self.rel_map[r_off] = r_add & 0xFFFFFFFFFFFFFFFF
                            self.rela_count += 1
                    rem -= cnt

    def dynsyms(self) -> Tuple[List[Tuple[str, int, int, int, int]], List[str], Optional[str]]:
        needed: List[str] = []
        soname: Optional[str] = None
        strtab_va = (self.dyn_tags.get(5) or [0])[0]
        strsz = (self.dyn_tags.get(10) or [0])[0]
        strtab = b""
        if strtab_va and strsz:
            so = self.va_to_off(strtab_va)
            if so is not None:
                strtab = self.mm[so : so + strsz]
        for v in self.dyn_tags.get(1, []):
            end = strtab.find(b"\x00", v)
            needed.append(strtab[v:end].decode("utf-8", "replace"))
        for v in self.dyn_tags.get(14, []):
            end = strtab.find(b"\x00", v)
            soname = strtab[v:end].decode("utf-8", "replace")

        syms: List[Tuple[str, int, int, int, int]] = []
        for sec in self.sections:
            if sec["type"] == self.SHT_DYNSYM and sec["size"]:
                link = self.sections[sec["link"]]
                st = self.mm[link["offset"] : link["offset"] + link["size"]]
                for p in range(sec["offset"], sec["offset"] + sec["size"], 24):
                    st_name, st_info, _oth, st_shndx, st_val, st_sz = struct.unpack_from(
                        "<IBBHQQ", self.mm, p
                    )
                    if st_name == 0:
                        continue
                    end = st.find(b"\x00", st_name)
                    nm = st[st_name:end].decode("utf-8", "replace")
                    syms.append((nm, st_info, st_shndx, st_val, st_sz))
                return syms, needed, soname

        # Sectionless fallback via DT_SYMTAB + DT_GNU_HASH
        symtab_va = (self.dyn_tags.get(6) or [0])[0]
        sym_off = self.va_to_off(symtab_va) if symtab_va else None
        if sym_off is not None and strtab:
            # Estimate count using GNU_HASH if present
            gh_va = (self.dyn_tags.get(0x6FFFFEF5) or [0])[0]
            max_sym = 0
            if gh_va:
                go = self.va_to_off(gh_va)
                if go is not None:
                    nbuckets, symoffset, bloom_size, _ = struct.unpack_from("<IIII", self.mm, go)
                    b_off = go + 16 + bloom_size * 8
                    buckets = struct.unpack_from(f"<{nbuckets}I", self.mm, b_off)
                    last_b = max(buckets) if buckets else 0
                    if last_b >= symoffset:
                        c_off = b_off + nbuckets * 4 + (last_b - symoffset) * 4
                        idx = last_b
                        while c_off + 4 <= self.size:
                            c = struct.unpack_from("<I", self.mm, c_off)[0]
                            idx += 1
                            c_off += 4
                            if c & 1:
                                break
                        max_sym = idx
                    else:
                        max_sym = symoffset
            for i in range(1, max_sym):
                p = sym_off + i * 24
                st_name, st_info, _oth, st_shndx, st_val, st_sz = struct.unpack_from(
                    "<IBBHQQ", self.mm, p
                )
                if st_name == 0 or st_name >= len(strtab):
                    continue
                end = strtab.find(b"\x00", st_name)
                nm = strtab[st_name:end].decode("utf-8", "replace")
                syms.append((nm, st_info, st_shndx, st_val, st_sz))
        return syms, needed, soname

    def build_id(self) -> Optional[str]:
        for off, sz, _ in self.notes:
            p = off
            end = off + sz
            while p + 12 <= end:
                nsz, dsz, ntype = struct.unpack_from("<III", self.mm, p)
                p += 12
                name = self.mm[p : p + nsz].rstrip(b"\x00")
                p += (nsz + 3) & ~3
                desc = self.mm[p : p + dsz]
                p += (dsz + 3) & ~3
                if name == b"GNU" and ntype == 3:
                    return desc.hex()
        return None

    def comment(self) -> Optional[str]:
        for s in self.sections:
            if s["name"] == ".comment" and s["size"]:
                raw = self.mm[s["offset"] : s["offset"] + min(s["size"], 4096)]
                parts = [x.decode("utf-8", "replace") for x in raw.split(b"\x00") if x]
                return " | ".join(dict.fromkeys(parts))[:400]
        return None

    def disasm(self, va: int, count: int = 20) -> List[str]:
        raw = self.read(va, count * 4)
        if not raw:
            return [f"0x{va:x}: <unmapped>"]
        out: List[str] = []
        if self.cs:
            for ins in self.cs.disasm(raw, va):
                hb = " ".join(f"{b:02X}" for b in ins.bytes)
                out.append(f"0x{ins.address:08x}: {hb}  {ins.mnemonic} {ins.op_str}")
        else:
            for i in range(0, len(raw), 4):
                hb = " ".join(f"{b:02X}" for b in raw[i : i + 4])
                w = struct.unpack_from("<I", raw, i)[0]
                out.append(f"0x{va+i:08x}: {hb}  (0x{w:08x})")
        return out

    def hex_bytes(self, va: int, nbytes: int) -> str:
        raw = self.read(va, nbytes)
        if not raw:
            return ""
        return " ".join(f"{b:02X}" for b in raw)

    def scan_pattern(self, pat: str, max_hits: int = 16) -> Tuple[int, List[int]]:
        """Exact port of SignatureResolver.cpp compile() + findIn() on PF_X segments."""
        tokens = pat.split()
        vals = bytearray()
        masks = bytearray()
        for t in tokens:
            if t in ("?", "??"):
                vals.append(0)
                masks.append(0)
            else:
                v = 0
                m = 0
                for idx, ch in enumerate(t):
                    sh = (1 - idx) * 4
                    if ch != "?":
                        v |= int(ch, 16) << sh
                        m |= 0xF << sh
                vals.append(v)
                masks.append(m)
        # Find longest exact run for fast re/bytes scan
        regex_parts = []
        for v, m in zip(vals, masks):
            if m == 0:
                regex_parts.append(b".")
            elif m == 0xFF:
                regex_parts.append(re.escape(bytes([v])))
            else:
                matching = bytes([b for b in range(256) if (b & m) == v])
                # Build character class escaping regex specials
                cls = bytearray()
                for b in matching:
                    if b in b"\\^-[]":
                        cls.append(ord("\\"))
                    cls.append(b)
                regex_parts.append(b"[" + bytes(cls) + b"]")
        rx = re.compile(b"".join(regex_parts), re.DOTALL)
        total = 0
        hits: List[int] = []
        for s in self.exec_loads:
            buf = self.mm[s["offset"] : s["offset"] + s["filesz"]]
            pos = 0
            while True:
                m = rx.search(buf, pos)
                if not m:
                    break
                total += 1
                if len(hits) < max_hits:
                    hits.append(s["vaddr"] + m.start())
                pos = m.start() + 1
        return total, hits

    def find_exact_bytes(self, needle: bytes, exec_only: bool = False, max_hits: int = 32) -> List[int]:
        out: List[int] = []
        segs = self.exec_loads if exec_only else self.loads
        for s in segs:
            start = s["offset"]
            end = start + s["filesz"]
            pos = start
            while True:
                idx = self.mm.find(needle, pos, end)
                if idx < 0:
                    break
                out.append(s["vaddr"] + (idx - start))
                if len(out) >= max_hits:
                    return out
                pos = idx + 1
        return out


def audit_fmod(elf: Elf64) -> Dict[str, Any]:
    syms, needed, soname = elf.dynsyms()
    exported = {nm: (val, sz) for nm, _info, shndx, val, sz in syms if shndx != 0}
    sym_status: Dict[str, Any] = {}
    for s in SPZR_FMOD_SYMBOLS:
        if s in exported:
            va, sz = exported[s]
            entry: Dict[str, Any] = {"present": True, "va": f"0x{va:x}", "size": sz}
            if s in (
                "_ZN4FMOD6System9playSoundEPNS_5SoundEPNS_12ChannelGroupEbPPNS_7ChannelE",
                "_ZN4FMOD14ChannelControl15set3DAttributesEPK11FMOD_VECTORS3_",
                "_ZN4FMOD6System23set3DListenerAttributesEiPK11FMOD_VECTORS3_S3_S3_",
                "_ZN4FMOD6System9createDSPEPK20FMOD_DSP_DESCRIPTIONPPNS_3DSPE",
            ):
                entry["disasm"] = elf.disasm(va, 10)
            sym_status[s] = entry
        else:
            sym_status[s] = {"present": False}
    missing = [k for k, v in sym_status.items() if not v["present"]]
    # Find any version strings like 2.02.xx or 2.03.xx
    vers = set()
    for m in re.finditer(rb"\b2\.0[0-9]\.[0-9]{1,3}\b", elf.mm):
        vers.add(m.group(0).decode())
    return {
        "build_id": elf.build_id(),
        "comment": elf.comment(),
        "soname": soname,
        "needed": needed,
        "loads": elf.loads,
        "dt_flags_1": elf.dyn_tags.get(0x6FFFFFFB, []),
        "dt_aarch64_bti_plt": 0x70000001 in elf.dyn_tags,
        "dt_aarch64_pac_plt": 0x70000003 in elf.dyn_tags,
        "version_strings": sorted(vers)[:20],
        "spzr_symbols_present": f"{len(SPZR_FMOD_SYMBOLS) - len(missing)}/{len(SPZR_FMOD_SYMBOLS)}",
        "spzr_symbols_missing": missing,
        "symbols": sym_status,
    }


def find_rtti_vtables(elf: Elf64, zts_names: List[str]) -> Dict[str, Dict[str, Any]]:
    # Build reverse map target_va -> [slot_vas]
    rev: Dict[int, List[int]] = {}
    for slot_va, target_va in elf.rel_map.items():
        rev.setdefault(target_va, []).append(slot_va)

    out: Dict[str, Dict[str, Any]] = {}
    for zts in zts_names:
        # Exact NUL-terminated mangled RTTI name string (preceded by NUL or non-alnum)
        raw_hits = elf.find_exact_bytes(zts.encode("ascii") + b"\x00", exec_only=False, max_hits=16)
        exact_zts = []
        for va in raw_hits:
            prev = elf.read(va - 1, 1)
            if prev is None or prev == b"\x00":
                exact_zts.append(va)
        ztis: List[int] = []
        for zva in exact_zts:
            for ref in rev.get(zva, []):
                # __class_type_info layout: [vptr_cxxabiv1, __name == zva] -> zti = ref - 8
                zti = ref - 8
                ztis.append(zti)
        vtables: List[Dict[str, Any]] = []
        for zti in ztis:
            for ref in rev.get(zti, []):
                # Itanium vtable prefix: [offset_to_top @ ref-8, typeinfo @ ref, slot0 @ ref+8]
                # Make sure ref+8 points to executable code (or __cxa_pure_virtual) and ref-8 is small signed offset_to_top!
                off_b = elf.read(ref - 8, 8)
                if not off_b:
                    continue
                off_top = struct.unpack_from("<q", off_b, 0)[0]
                if not (-0x10000 <= off_top <= 0x10000):
                    continue
                # Ensure ref-8 is NOT itself a relocated pointer (which would mean this is base_class_type_info array!)
                if (ref - 8) in elf.rel_map:
                    continue
                addr_point = ref + 8
                fp0 = elf.read_ptr(addr_point)
                if not fp0 or not elf.is_exec_va(fp0):
                    continue
                # Count slots
                sc = 0
                for k in range(1024):
                    sv = addr_point + k * 8
                    fp = elf.read_ptr(sv)
                    if fp is None:
                        break
                    # Stop at next vtable header (offset_to_top == small int, not exec)
                    if not elf.is_exec_va(fp):
                        # Could be pure virtual PLT (still exec) or 0 -> stop
                        break
                    sc += 1
                if sc >= 4:
                    vtables.append(
                        {
                            "address_point": addr_point,
                            "address_point_hex": f"0x{addr_point:x}",
                            "offset_to_top": off_top,
                            "slot_count": sc,
                        }
                    )
        vtables.sort(key=lambda d: (abs(d["offset_to_top"]), -d["slot_count"]))
        out[zts] = {
            "zts": [f"0x{x:x}" for x in exact_zts],
            "zti": [f"0x{x:x}" for x in ztis],
            "vtables": vtables,
        }
    return out


def simulate_anchor_2660(elf: Elf64) -> Dict[str, Any]:
    """Exact port of SignatureResolver.cpp anchorIn() under SPZR_NEWER_SUPPORT."""
    core_tail = bytes([0xD0, 0x3B, 0xD5, 0xF3, 0x03, 0x00, 0xAA, 0xF4, 0x03, 0x01, 0x2A])
    raw_hits = []
    accepted = []
    for s in elf.exec_loads:
        buf = elf.mm[s["offset"] : s["offset"] + s["filesz"]]
        pos = 1
        while True:
            idx = buf.find(core_tail, pos)
            if idx < 0:
                break
            i = idx - 1
            pos = idx + 1
            if (buf[i] & 0xF0) != 0x50:
                continue
            anchor_va = s["vaddr"] + i
            tail_ok = (
                i + 12 + 16 <= len(buf)
                and buf[i + 15] == 0xF9
                and buf[i + 19] == 0xF8
                and buf[i + 23] == 0xF9
                and buf[i + 27] == 0xF9
            )
            tail_b3 = [f"0x{buf[i+12+k*4+3]:02X}" for k in range(6) if i + 12 + k * 4 + 3 < len(buf)]
            entry_va = 0
            pairs = 0
            had_sub_sp = False
            for back in (4, 8, 12, 16):
                if i < back + 4:
                    break
                ins = i - back
                if buf[ins + 3] == 0x91 and buf[ins] == 0xFD and (buf[ins + 1] & 0x03) == 0x03:
                    st = ins
                    while st >= 4 and buf[st - 1] in (0xA9, 0x6D):
                        pairs += 1
                        st -= 4
                    if st >= 4 and buf[st - 1] == 0xD1 and (buf[st - 3] & 0x03) == 0x03:
                        had_sub_sp = True
                        st -= 4
                    entry_va = s["vaddr"] + st
                    break
            ok = entry_va != 0 and tail_ok and (2 <= pairs <= 12)
            rec = {
                "anchor_va": f"0x{anchor_va:x}",
                "entry_va": f"0x{entry_va:x}" if entry_va else None,
                "tpidr_byte": f"0x{buf[i]:02X} (x{16 + (buf[i] & 0xF)})",
                "pairs": pairs,
                "had_sub_sp": had_sub_sp,
                "tail_ok": tail_ok,
                "tail_b3": tail_b3,
                "accepted": ok,
                "disasm_entry": elf.disasm(entry_va, 22) if entry_va else elf.disasm(anchor_va - 24, 22),
            }
            raw_hits.append(rec)
            if ok:
                accepted.append(rec)
    return {
        "raw_count": len(raw_hits),
        "accepted_count": len(accepted),
        "resolved": accepted[0]["entry_va"] if len(accepted) == 1 else None,
        "raw_hits": raw_hits[:20],
    }


def simulate_decode_actor_state_vector(elf: Elf64, vtable_va: int) -> Dict[str, Any]:
    """Exact port of newer2660::decodeActorStateVectorOffset()."""
    pos_cands = []
    confirms = []
    for slot in range(96):
        fn = elf.read_ptr(vtable_va + slot * 8)
        if not fn or not elf.is_exec_va(fn) or (fn & 3):
            continue
        raw = elf.read(fn, 32)
        if not raw or len(raw) < 32:
            continue
        w = struct.unpack_from("<8I", raw, 0)
        k = 1 if w[0] in (0xD503245F, 0xD50324DF, 0xD503233F, 0xD503237F) else 0
        if (w[k] & 0xFFC003E0) != 0xF9400000:
            continue
        rd = w[k] & 0x1F
        off = ((w[k] >> 10) & 0xFFF) * 8
        if not (0x80 <= off <= 0x800):
            continue
        if (
            rd != 31
            and w[k + 1] == (0x2D400400 | (rd << 5))
            and w[k + 2] == (0xBD400802 | (rd << 5))
            and w[k + 3] == 0xD65F03C0
        ) or (
            rd != 31
            and w[k + 1] == (0xBD400802 | (rd << 5))
            and w[k + 2] == (0x2D400400 | (rd << 5))
            and w[k + 3] == 0xD65F03C0
        ):
            pos_cands.append({"slot": slot, "offset": f"0x{off:x}", "off_int": off, "hfa": True, "va": f"0x{fn:x}"})
            continue
        if rd == 0 and w[k + 1] == 0xD65F03C0:
            pos_cands.append({"slot": slot, "offset": f"0x{off:x}", "off_int": off, "hfa": False, "va": f"0x{fn:x}"})
            continue
        if w[k + 2] == 0xD65F03C0 and (w[k + 1] & 0xFFC003FF) == (0x91000000 | (rd << 5)):
            imm = (w[k + 1] >> 10) & 0xFFF
            if imm in (0x0C, 0x18):
                confirms.append({"slot": slot, "offset": f"0x{off:x}", "off_int": off, "kind": f"add_0x{imm:x}", "va": f"0x{fn:x}"})
                continue
        txy = tz = ret = False
        for j in range(k + 1, min(k + 6, 8)):
            ins = w[j]
            if ins == 0xD65F03C0:
                ret = True
                break
            if (ins & 0xFFFFFFE0) == (0xF9000C00 | (rd << 5)):
                txy = True
            if (ins & 0xFFFF83E0) == (0x29030000 | (rd << 5)):
                txy = True
            if (ins & 0xFFFFFFE0) == (0xB9002000 | (rd << 5)):
                tz = True
        if ret and txy and tz:
            confirms.append({"slot": slot, "offset": f"0x{off:x}", "off_int": off, "kind": "setPosDelta", "va": f"0x{fn:x}"})

    chosen = {"offset": "0x228", "autoDetected": False, "crossConfirmed": False, "getPosSlot": -1, "confirmSlot": -1}
    found = False
    for want_hfa in (True, False):
        if found:
            break
        for pc in pos_cands:
            if pc["hfa"] != want_hfa:
                continue
            for cf in confirms:
                if cf["off_int"] == pc["off_int"]:
                    chosen = {
                        "offset": pc["offset"],
                        "autoDetected": True,
                        "crossConfirmed": True,
                        "getPosSlot": pc["slot"],
                        "confirmSlot": cf["slot"],
                    }
                    found = True
                    break
            if found:
                break
    if not found:
        hfas = [p for p in pos_cands if p["hfa"]]
        if len(hfas) == 1:
            chosen = {
                "offset": hfas[0]["offset"],
                "autoDetected": True,
                "crossConfirmed": False,
                "getPosSlot": hfas[0]["slot"],
                "confirmSlot": -1,
            }
    return {"result": chosen, "pos_cands": pos_cands, "confirms": confirms}


def find_client_update_general(elf: Elf64, ci_vtable: Optional[int]) -> Dict[str, Any]:
    """Independently locate ClientInstance::update(bool) via BOTH vtable & register-free search."""
    out: Dict[str, Any] = {"vtable_candidates": [], "code_candidates": []}

    # 1) Search ALL slots of ClientInstance primary vtable for functions taking (this, bool)
    # that save x0 -> callee-saved and w1 -> callee-saved (MOV wN, w1 = 0x2A0103E0 | N)
    # and have a sizable frame (sub sp, sp, #0x100..0x600)!
    if ci_vtable:
        for slot in range(512):
            fp = elf.read_ptr(ci_vtable + slot * 8)
            if not fp or not elf.is_exec_va(fp):
                break
            raw = elf.read(fp, 22 * 4)
            if not raw or len(raw) < 22 * 4:
                continue
            ws = struct.unpack_from("<22I", raw, 0)
            has_mov_x0 = any((w & 0xFFFFFFE0) == 0xAA0003E0 and (w & 0x1F) >= 19 for w in ws[:16])
            has_mov_w1 = any((w & 0xFFFFFFE0) == 0x2A0103E0 and (w & 0x1F) >= 19 for w in ws[:16])
            has_tpidr = any((w & 0xFFFFFFE0) == 0xD53BD040 for w in ws[:16])
            sub_imm = 0
            for w in ws[:12]:
                if (w & 0xFFC003FF) == 0xD10003FF:
                    imm = (w >> 10) & 0xFFF
                    if imm > sub_imm:
                        sub_imm = imm
            if has_mov_x0 and has_mov_w1 and (has_tpidr or sub_imm >= 0x80):
                out["vtable_candidates"].append(
                    {
                        "slot": slot,
                        "vtable_off": f"0x{slot*8:x}",
                        "va": f"0x{fp:x}",
                        "sub_sp": f"0x{sub_imm:x}",
                        "has_tpidr": has_tpidr,
                        "prev_4": elf.disasm(fp - 16, 4),
                        "hex_80": elf.hex_bytes(fp, 80),
                        "disasm_32": elf.disasm(fp, 32),
                    }
                )

    # 2) Also search the ClientInstance TU (around ci_vtable slot 25..35 functions) for ANY
    # function (virtual OR non-virtual!) with:
    #   - 3..10 callee-saved store pairs
    #   - sub sp, sp, #0x100..0x800
    #   - mov xA, x0 (A in 19..28) AND mov wB, w1 (B in 19..28)
    #   - first virtual call on x0 (`ldr xC, [x0]; ldr xC, [xC, #0x400..0x700]; blr xC`)
    tu_lo, tu_hi = 0, 0
    if ci_vtable:
        sample_vas = []
        for slot in range(10, 60):
            fp = elf.read_ptr(ci_vtable + slot * 8)
            if fp and elf.is_exec_va(fp):
                sample_vas.append(fp)
        if sample_vas:
            sample_vas.sort()
            med = sample_vas[len(sample_vas) // 2]
            tu_lo = max(0, med - 0x400000)
            tu_hi = med + 0x400000
    for s in elf.exec_loads:
        lo = max(s["vaddr"], tu_lo) if tu_hi else s["vaddr"]
        hi = min(s["vaddr"] + s["filesz"], tu_hi) if tu_hi else (s["vaddr"] + s["filesz"])
        if hi <= lo:
            continue
        buf = elf.mm[s["offset"] + (lo - s["vaddr"]) : s["offset"] + (hi - s["vaddr"])]
        # Search for `d0 3b d5` (MRS xN, TPIDR_EL0)
        pos = 1
        while True:
            idx = buf.find(b"\xd0\x3b\xd5", pos)
            if idx < 0:
                break
            pos = idx + 1
            i = idx - 1
            if (i & 3) != 0 or i < 24 or i + 48 > len(buf):
                continue
            if (buf[i] & 0xE0) != 0x40:
                continue
            win = struct.unpack_from("<14I", buf, i - 8)
            has_x0 = any((w & 0xFFFFFFE0) == 0xAA0003E0 and 19 <= (w & 0x1F) <= 28 for w in win)
            has_w1 = any((w & 0xFFFFFFE0) == 0x2A0103E0 and 19 <= (w & 0x1F) <= 28 for w in win)
            if not (has_x0 and has_w1):
                continue
            # Check for `ldr xC, [x0]` + `ldr xC, [xC, #voff]` + `blr xC`
            vcall_off = None
            for k in range(len(win) - 2):
                if (win[k] & 0xFFFFFFE0) == 0xF9400000:
                    rc = win[k] & 0x1F
                    if (win[k + 1] & 0xFFC003E0) == (0xF9400000 | (rc << 5)):
                        rd2 = win[k + 1] & 0x1F
                        if win[k + 2] == (0xD63F0000 | (rd2 << 5)):
                            vcall_off = ((win[k + 1] >> 10) & 0xFFF) * 8
                            break
            if vcall_off is None:
                continue
            # Walk back to function start
            ent = i
            for back in range(4, 64, 4):
                w = struct.unpack_from("<I", buf, i - back)[0]
                # Pre-index STP or SUB SP opening
                if (w & 0xFFE003E0) in (0xA9A003E0, 0x6DA003E0):
                    ent = i - back
                    # Check if SUB SP or PACIASP/BTI precedes
                    if ent >= 4:
                        wp = struct.unpack_from("<I", buf, ent - 4)[0]
                        if (wp & 0xFF8003FF) == 0xD10003FF or wp in (0xD503233F, 0xD503245F, 0xD50324DF):
                            ent -= 4
                    break
            eva = lo + ent
            out["code_candidates"].append(
                {
                    "entry_va": f"0x{eva:x}",
                    "mrs_va": f"0x{lo + i:x}",
                    "first_vcall_off": f"0x{vcall_off:x} (slot {vcall_off//8})",
                    "prev_4": elf.disasm(eva - 16, 4),
                    "hex_80": elf.hex_bytes(eva, 80),
                    "disasm_30": elf.disasm(eva, 30),
                }
            )
            if len(out["code_candidates"]) >= 25:
                break
    return out


def test_pattern_list(elf: Elf64, name: str, patterns: List[str]) -> Dict[str, Any]:
    variants = []
    winner = None
    for idx, pat in enumerate(patterns):
        hits, vas = elf.scan_pattern(pat, max_hits=8)
        v: Dict[str, Any] = {
            "index": idx,
            "hits": hits,
            "vas": [f"0x{x:x}" for x in vas],
        }
        if hits >= 1:
            v["first_prev4"] = elf.disasm(vas[0] - 16, 4)
            v["first_disasm"] = elf.disasm(vas[0], 20)
        variants.append(v)
        if winner is None and hits == 1:
            winner = {"variant": idx, "va": f"0x{vas[0]:x}"}
    return {"name": name, "resolved": winner, "variants": variants}


def audit_minecraftpe(elf: Elf64) -> Dict[str, Any]:
    print("[mc] loading relocations (RELA + RELR)...", flush=True)
    elf.load_relocations()
    print(f"[mc] relocations loaded: rela={elf.rela_count}, relr={elf.relr_count}, total={len(elf.rel_map)}", flush=True)

    syms, needed, soname = elf.dynsyms()
    fmod_imports = sorted([nm for nm, _i, shndx, _v, _s in syms if shndx == 0 and "FMOD" in nm])
    fmod_c_imports = sorted([nm for nm, _i, shndx, _v, _s in syms if shndx == 0 and nm.startswith("FMOD_")])

    # Version strings
    ver_hits = set()
    for m in re.finditer(rb"\b(?:1\.26\.[0-9]{1,3}(?:\.[0-9]{1,3})?|26\.[0-9]{1,3}(?:\.[0-9]{1,3})?)\b", elf.mm):
        s = m.group(0).decode()
        if s.startswith(("1.26.", "26.6", "26.5", "26.7")):
            ver_hits.add(s)

    print("[mc] testing verbatim SPZR Newer Support (26.60) patterns on 26.62...", flush=True)
    ns_tests = {
        "kClientUpdatePatterns": test_pattern_list(elf, "kClientUpdatePatterns", NS2660_CLIENT_UPDATE),
        "resolveByAnchor": simulate_anchor_2660(elf),
        "kGetLocalPlayerPatterns": test_pattern_list(elf, "kGetLocalPlayerPatterns", NS2660_GET_LOCAL_PLAYER),
        "kGetRegionPatterns": test_pattern_list(elf, "kGetRegionPatterns", NS2660_GET_REGION),
        "kBlockSolidPatterns": test_pattern_list(elf, "kBlockSolidPatterns", NS2660_BLOCK_SOLID),
    }

    print("[mc] resolving RTTI vtables...", flush=True)
    rtti = find_rtti_vtables(
        elf,
        [
            "14ClientInstance",
            "15IClientInstance",
            "11BlockSource",
            "12IBlockSource",
            "5Actor",
            "3Mob",
            "6Player",
            "11LocalPlayer",
            "11SoundEngine",
            "15FMODSoundPlayer",
            "18SoundPlayerAndroid",
        ],
    )

    def primary_vt(cls: str) -> Optional[int]:
        vts = rtti.get(cls, {}).get("vtables", [])
        for v in vts:
            if v["offset_to_top"] == 0:
                return v["address_point"]
        return vts[0]["address_point"] if vts else None

    ci_vt = primary_vt("14ClientInstance")
    bs_vt = primary_vt("11BlockSource")
    actor_vt = primary_vt("5Actor")
    player_vt = primary_vt("6Player")
    lp_vt = primary_vt("11LocalPlayer")

    # RTTI-independent fallback for ClientInstance vtable (via getLocalPlayer/getRegion hit)
    if not ci_vt:
        known_ci_fns = set()
        for pk in ("kGetLocalPlayerPatterns", "kGetRegionPatterns"):
            res = ns_tests[pk].get("resolved")
            if res:
                known_ci_fns.add(int(res["va"], 16))
            for vv in ns_tests[pk]["variants"]:
                for hx in vv["vas"]:
                    known_ci_fns.add(int(hx, 16))
        for sva, tva in elf.rel_map.items():
            if tva in known_ci_fns:
                vb = sva
                for back in range(1, 80):
                    pv = elf.read_ptr(sva - back * 8)
                    if not pv or not elf.is_exec_va(pv):
                        vb = sva - (back - 1) * 8
                        break
                # Count slots
                sc = 0
                for k in range(600):
                    pv = elf.read_ptr(vb + k * 8)
                    if not pv or not elf.is_exec_va(pv):
                        break
                    sc += 1
                if sc >= 300:
                    ci_vt = vb
                    rtti.setdefault("14ClientInstance_fallback", {"zts": [], "zti": [], "vtables": []})[
                        "vtables"
                    ].append({"address_point": vb, "address_point_hex": f"0x{vb:x}", "offset_to_top": 0, "slot_count": sc})
                    break

    # RTTI-independent BlockPos->(int,int,int) vtable-forwarding thunk finder
    bs_thunk_scan: List[Dict[str, Any]] = []
    for s in elf.exec_loads:
        buf = elf.mm[s["offset"] : s["offset"] + s["filesz"]]
        # Search for `ldr w3, [x1, #8]` = 0xB9400823 -> bytes 23 08 40 B9
        needle = b"\x23\x08\x40\xb9"
        pos = 0
        while True:
            idx = buf.find(needle, pos)
            if idx < 0:
                break
            pos = idx + 4
            if (idx & 3) != 0 or idx < 8 or idx + 24 > len(buf):
                continue
            # Check small 6..7 instruction window starting at idx-4 or idx-8 for:
            # LDR Xv,[X0] + LDP Wa,Wb,[X1] + LDR Xfn,[Xv,#voff] + BR Xfn
            for base_rel in (idx - 8, idx - 4, idx):
                if base_rel < 0 or base_rel + 28 > len(buf):
                    continue
                ws = struct.unpack_from("<7I", buf, base_rel)
                has_ldp_x1 = any((w & 0xFFFF83E0) == 0x29400020 for w in ws[:5])
                if not has_ldp_x1:
                    continue
                vreg = None
                vslot = None
                br_at = None
                for k, w in enumerate(ws):
                    if (w & 0xFFFFFFE0) == 0xF9400000:
                        vreg = w & 0x1F
                    elif vreg is not None and (w & 0xFFC003E0) == (0xF9400000 | (vreg << 5)):
                        vslot = (w >> 10) & 0xFFF
                    elif (w & 0xFFFFFC1F) == 0xD61F0000:
                        br_at = k
                        break
                if vslot is not None and br_at is not None and 30 <= vslot <= 90:
                    tva = s["vaddr"] + base_rel
                    if not bs_thunk_scan or bs_thunk_scan[-1]["va"] != f"0x{tva:x}":
                        bs_thunk_scan.append({
                            "va": f"0x{tva:x}",
                            "vslot": vslot,
                            "voff": f"0x{vslot*8:x}",
                            "hex": elf.hex_bytes(tva, (br_at + 1) * 4),
                            "disasm": elf.disasm(tva, br_at + 1),
                        })
                    break
            if len(bs_thunk_scan) >= 30:
                break

    # Check ALL FMOD-like dynamic imports (case-insensitive) + AAudio/OpenSLES
    audio_imports = sorted(
        [
            nm
            for nm, _i, shndx, _v, _s in syms
            if shndx == 0 and any(k in nm.lower() for k in ("fmod", "aaudio", "slcreateengine", "openal"))
        ]
    )

    # Dump ClientInstance primary vtable slots 0..60 (full disasm for 24..46) and check where update() lives!
    ci_slots: List[Dict[str, Any]] = []
    if ci_vt:
        print(f"[mc] inspecting ClientInstance primary vtable @ 0x{ci_vt:x}...", flush=True)
        for s in range(60):
            fp = elf.read_ptr(ci_vt + s * 8)
            if not fp or not elf.is_exec_va(fp):
                break
            entry: Dict[str, Any] = {
                "slot": s,
                "voff": f"0x{s*8:x}",
                "va": f"0x{fp:x}",
            }
            if 24 <= s <= 46:
                entry["hex_96"] = elf.hex_bytes(fp, 96)
                entry["disasm"] = elf.disasm(fp, 26)
                # Disassemble any final tail-branch or BL target to identify getRegion vs getLocalPlayer vs getCameraEntity!
                raw = elf.read(fp, 26 * 4) or b""
                callees = []
                for o in range(0, len(raw), 4):
                    w = struct.unpack_from("<I", raw, o)[0]
                    if (w & 0x7C000000) == 0x14000000:
                        is_bl = bool(w & 0x80000000)
                        imm26 = w & 0x03FFFFFF
                        if imm26 & (1 << 25):
                            imm26 -= 1 << 26
                        tva = fp + o + imm26 * 4
                        if elf.is_exec_va(tva):
                            callees.append({
                                "at": f"+0x{o:x}",
                                "kind": "bl" if is_bl else "b",
                                "target": f"0x{tva:x}",
                                "head": elf.disasm(tva, 8),
                            })
                        if not is_bl and o >= 16:
                            break
                entry["callees"] = callees
            else:
                entry["disasm"] = elf.disasm(fp, 4)
            ci_slots.append(entry)

    print("[mc] independently locating ClientInstance::update(bool)...", flush=True)
    ci_update_discovery = find_client_update_general(elf, ci_vt)

    # Check if any candidate update VA appears in ClientInstance vtable (all 500 slots)!
    ci_all_slot_map: Dict[int, List[int]] = {}
    if ci_vt:
        for s in range(600):
            fp = elf.read_ptr(ci_vt + s * 8)
            if not fp or not elf.is_exec_va(fp):
                break
            ci_all_slot_map.setdefault(fp, []).append(s)
        for c in ci_update_discovery["code_candidates"]:
            va_int = int(c["entry_va"], 16)
            c["ci_vtable_slots"] = ci_all_slot_map.get(va_int, [])

    # Inspect Actor / LocalPlayer StateVectorComponent!
    actor_audit: Dict[str, Any] = {}
    for label, vt in [("Actor", actor_vt), ("Player", player_vt), ("LocalPlayer", lp_vt)]:
        if not vt:
            continue
        print(f"[mc] auditing {label} vtable @ 0x{vt:x}...", flush=True)
        sim = simulate_decode_actor_state_vector(elf, vt)
        slots_dump = []
        for s in range(40):
            fp = elf.read_ptr(vt + s * 8)
            if not fp or not elf.is_exec_va(fp):
                break
            slots_dump.append({"slot": s, "voff": f"0x{s*8:x}", "va": f"0x{fp:x}", "disasm": elf.disasm(fp, 7)})
        actor_audit[label] = {
            "vtable": f"0x{vt:x}",
            "decode_sim": sim,
            "slots_0_39": slots_dump if label == "LocalPlayer" else [],
        }

    # Inspect BlockSource vtable & isSolidBlockingBlock!
    bs_audit: Dict[str, Any] = {}
    if bs_vt:
        print(f"[mc] auditing BlockSource vtable @ 0x{bs_vt:x}...", flush=True)
        head_slots = []
        for s in range(8):
            fp = elf.read_ptr(bs_vt + s * 8)
            head_slots.append({"slot": s, "voff": f"0x{s*8:x}", "va": f"0x{fp:x}" if fp else None,
                               "is_exec": bool(fp and elf.is_exec_va(fp)),
                               "disasm": elf.disasm(fp, 5) if (fp and elf.is_exec_va(fp)) else []})
        solid_slots = []
        for s in range(44, 72):
            fp = elf.read_ptr(bs_vt + s * 8)
            if not fp or not elf.is_exec_va(fp):
                break
            d = elf.disasm(fp, 24)
            # Check if this is a BlockPos unpacking thunk or (int,int,int) -> getBlock -> Block::isSolidBlockingBlock!
            raw = elf.read(fp, 24 * 4) or b""
            callees = []
            for o in range(0, len(raw), 4):
                w = struct.unpack_from("<I", raw, o)[0]
                if (w & 0x7C000000) == 0x14000000:
                    imm26 = w & 0x03FFFFFF
                    if imm26 & (1 << 25):
                        imm26 -= 1 << 26
                    tva = fp + o + imm26 * 4
                    if elf.is_exec_va(tva):
                        callees.append({"target": f"0x{tva:x}", "disasm": elf.disasm(tva, 12)})
            solid_slots.append({
                "slot": s,
                "voff": f"0x{s*8:x}",
                "va": f"0x{fp:x}",
                "hex_32": elf.hex_bytes(fp, 32),
                "disasm": d,
                "callees": callees[:4],
            })
        bs_audit = {
            "vtable": f"0x{bs_vt:x}",
            "slots_0_7": head_slots,
            "slots_44_71": solid_slots,
        }

    # Also check ALL subclasses of BlockSource (search for vtables containing BlockSource slot 50..58 functions)!
    bs_subclasses: List[Dict[str, Any]] = []
    if bs_vt:
        anchor_fns = set()
        for s in (10, 15, 20, 30, 50, 54, 55):
            fp = elf.read_ptr(bs_vt + s * 8)
            if fp and elf.is_exec_va(fp):
                anchor_fns.add(fp)
        cand_vts: Dict[int, int] = {}
        for sva, tva in elf.rel_map.items():
            if tva in anchor_fns:
                # Walk back to offset_to_top / zti
                vb = sva
                for back in range(1, 120):
                    pv = elf.read_ptr(sva - back * 8)
                    if not pv or not elf.is_exec_va(pv):
                        vb = sva - (back - 1) * 8
                        break
                cand_vts[vb] = cand_vts.get(vb, 0) + 1
        for vb, cnt in sorted(cand_vts.items(), key=lambda kv: -kv[1])[:10]:
            zti_va = elf.read_ptr(vb - 8)
            zts_str = None
            if zti_va:
                zts_va = elf.read_ptr(zti_va + 8)
                if zts_va:
                    zb = elf.read(zts_va, 64)
                    if zb and b"\x00" in zb:
                        zts_str = zb[: zb.index(b"\x00")].decode("utf-8", "replace")
            fp2 = elf.read_ptr(vb + 2 * 8)
            fp54 = elf.read_ptr(vb + 54 * 8)
            fp55 = elf.read_ptr(vb + 55 * 8)
            bs_subclasses.append({
                "vtable": f"0x{vb:x}",
                "zts": zts_str,
                "shared_slots": cnt,
                "slot2_exec": bool(fp2 and elf.is_exec_va(fp2)),
                "slot54": f"0x{fp54:x}" if fp54 else None,
                "slot55": f"0x{fp55:x}" if fp55 else None,
            })
    bs_audit["subclass_vtables"] = bs_subclasses

    # Clean rtti hex output
    rtti_out = {}
    for k, v in rtti.items():
        rtti_out[k] = {
            "zts": v["zts"],
            "zti": v["zti"],
            "vtables": [
                {"va": x["address_point_hex"], "offset_to_top": x["offset_to_top"], "slots": x["slot_count"]}
                for x in v["vtables"][:6]
            ],
        }

    # =========================================================================
    # DEEP END-TO-END CALL-GRAPH & ABI TRACE ON 26.62
    # =========================================================================
    print("[mc] running deep end-to-end call-graph & FMOD trace...", flush=True)
    deep: Dict[str, Any] = {}

    def find_direct_callers(target_va: int, max_out: int = 24) -> List[Dict[str, Any]]:
        """Fast AArch64 B/BL caller scanner across PF_X segments."""
        res = []
        # B/BL have opcode byte3 in {0x14..0x17, 0x94..0x97}. Search via regex on byte3?
        # Even faster: use objdump or chunked numpy/memoryview, or match low byte!
        # Wait: target_va is 4-byte aligned; at caller_va, imm26 = (target_va - caller_va) >> 2.
        # Only ~2% of instructions have b3 in (0x14..0x17, 0x94..0x97); use re.finditer!
        rx = re.compile(rb"[\x14-\x17\x94-\x97]")
        for seg in elf.exec_loads:
            base = seg["vaddr"]
            s_off = seg["offset"]
            lo_va = max(base, target_va - 0x07FFFFFC)
            hi_va = min(base + seg["filesz"] - 4, target_va + 0x07FFFFFC)
            if hi_va < lo_va:
                continue
            buf = elf.mm[s_off + (lo_va - base) : s_off + (hi_va - base) + 4]
            for m in rx.finditer(buf):
                idx = m.start()
                if (idx & 3) != 3:
                    continue
                pos = idx - 3
                w = struct.unpack_from("<I", buf, pos)[0]
                imm = w & 0x03FFFFFF
                if imm & (1 << 25):
                    imm -= 1 << 26
                cva = lo_va + pos
                if cva + imm * 4 == target_va:
                    res.append({
                        "caller_va": f"0x{cva:x}",
                        "kind": "bl" if (w & 0x80000000) else "b",
                        "context": elf.disasm(cva - 24, 16),
                    })
                    if len(res) >= max_out:
                        return res
        return res

    # D1) Who references or calls 0x09b6ee58 (ClientInstance::update)?
    cu_va = 0x09B6EE58
    cu_rel_refs = [f"0x{sva:x}" for sva, tva in elf.rel_map.items() if tva == cu_va]
    # Check which vtable owns cu_rel_refs!
    cu_vt_info = []
    if ci_vt:
        for ref_s in cu_rel_refs:
            rva = int(ref_s, 16)
            delta = rva - ci_vt
            cu_vt_info.append({"slot_addr": ref_s, "delta_from_ci_primary": delta, "ci_slot_if_primary": delta // 8})
    deep["client_update_0x9b6ee58"] = {
        "vtable_or_data_refs": cu_vt_info,
        "direct_callers": find_direct_callers(cu_va, 16),
        "disasm_head_50": elf.disasm(cu_va, 50),
        "ci_slot173_0x568": elf.disasm(elf.read_ptr(ci_vt + 0x568) or 0, 12) if ci_vt else [],
        "ci_slot157_0x4e8": elf.disasm(elf.read_ptr(ci_vt + 0x4E8) or 0, 12) if ci_vt else [],
        "ci_slots_15_25": [
            {
                "slot": sl,
                "voff": f"0x{sl*8:x}",
                "va": f"0x{(elf.read_ptr(ci_vt + sl*8) or 0):x}",
                "disasm": elf.disasm(elf.read_ptr(ci_vt + sl * 8) or 0, 14),
            }
            for sl in range(15, 26)
        ] if ci_vt else [],
    }
    # Check ClientInstance secondary vtables too!
    sec_vts = []
    for vinfo in rtti.get("14ClientInstance", {}).get("vtables", []):
        vaddr = vinfo["address_point"]
        slots_vas = []
        for k in range(min(vinfo["slot_count"], 40)):
            fp = elf.read_ptr(vaddr + k * 8)
            if fp == cu_va or (fp and 0x09B6E000 <= fp <= 0x09B71000):
                slots_vas.append({"slot": k, "va": f"0x{fp:x}", "disasm": elf.disasm(fp, 6)})
        sec_vts.append({
            "va": vinfo["address_point_hex"],
            "offset_to_top": vinfo["offset_to_top"],
            "slot_count": vinfo["slot_count"],
            "update_area_slots": slots_vas,
        })
    deep["client_instance_all_vtables_update_check"] = sec_vts

    # Check ALL slots of ClientInstance primary vtable pointing into 0x09b6d000..0x09b72000!
    ci_update_tu_slots = []
    if ci_vt:
        for sl in range(450):
            fp = elf.read_ptr(ci_vt + sl * 8)
            if not fp or not elf.is_exec_va(fp):
                break
            if 0x09B6D000 <= fp <= 0x09B72000:
                ci_update_tu_slots.append({
                    "slot": sl,
                    "voff": f"0x{sl*8:x}",
                    "va": f"0x{fp:x}",
                    "disasm": elf.disasm(fp, 12),
                })
    deep["ci_primary_slots_in_update_region"] = ci_update_tu_slots

    # D2) Full trace of getRegion (0x9b7f63c) -> Actor::tryGetFromEntity (0xfdb4244) -> Actor::getDimensionBlockSource (0xfd82e8c)
    deep["getRegion_chain"] = {
        "getRegion_full": elf.disasm(0x09B7F63C, 38),
        "actor_tryGetFromEntity_0xfdb4244": elf.disasm(0x0FDB4244, 30),
        "actor_getDimensionBlockSource_0xfd82e8c": elf.disasm(0x0FD82E8C, 36),
        "localPlayer_tryGetFromEntity_0xaf682f0": elf.disasm(0x0AF682F0, 30),
    }
    # Follow any branch/call inside 0xfd82e8c!
    gdbs_raw = elf.read(0x0FD82E8C, 36 * 4) or b""
    gdbs_callees = []
    for o in range(0, len(gdbs_raw), 4):
        w = struct.unpack_from("<I", gdbs_raw, o)[0]
        if (w & 0x7C000000) == 0x14000000:
            imm = w & 0x03FFFFFF
            if imm & (1 << 25):
                imm -= 1 << 26
            tva = 0x0FD82E8C + o + imm * 4
            if elf.is_exec_va(tva):
                gdbs_callees.append({"at": f"+0x{o:x}", "target": f"0x{tva:x}", "disasm": elf.disasm(tva, 20)})
    deep["getRegion_chain"]["gdbs_callees"] = gdbs_callees

    # Check ALL callers of ci->vtable[30] (0xf0) in ClientInstance area to confirm how MC uses getRegion()!
    ci_slot30_uses = []
    sraw = elf.read(0x09B60000, 0x40000) or b""
    for o in range(0, len(sraw) - 48, 4):
        w = struct.unpack_from("<I", sraw, o)[0]
        if (w & 0xFFFFFC00) == 0xF9407800:  # ldr xN, [xM, #0xf0] (slot 30)
            rn = w & 0x1F
            w1 = struct.unpack_from("<I", sraw, o + 4)[0]
            if w1 == (0xD63F0000 | (rn << 5)):
                cva = 0x09B60000 + o
                ci_slot30_uses.append({"at": f"0x{cva:x}", "disasm": elf.disasm(cva - 4, 14)})
                if len(ci_slot30_uses) >= 10:
                    break
    deep["ci_slot30_call_samples"] = ci_slot30_uses

    # D3) Full trace of BlockSource::isSolidBlockingBlock -> getBlock -> Block::isSolidBlockingBlock -> 0x10926fd0!
    deep["block_solid_chain"] = {
        "slot54_thunk_0x10373c18": elf.disasm(0x10373C18, 8),
        "slot55_impl_0x10373bb8": elf.disasm(0x10373BB8, 25),
        "slot2_getBlock_0x10371934": elf.disasm(0x10371934, 42),
        "block_isSolidBlockingBlock_0x109f9494": elf.disasm(0x109F9494, 10),
        "blockLegacy_isSolidBlockingBlock_0x10926fd0": elf.disasm(0x10926FD0, 40),
        "slot54_direct_callers": find_direct_callers(0x10373C18, 12),
    }
    # Follow any branch/call inside 0x10926fd0!
    bl_raw = elf.read(0x10926FD0, 40 * 4) or b""
    bl_callees = []
    for o in range(0, len(bl_raw), 4):
        w = struct.unpack_from("<I", bl_raw, o)[0]
        if (w & 0x7C000000) == 0x14000000:
            imm = w & 0x03FFFFFF
            if imm & (1 << 25):
                imm -= 1 << 26
            tva = 0x10926FD0 + o + imm * 4
            if elf.is_exec_va(tva):
                bl_callees.append({"at": f"+0x{o:x}", "target": f"0x{tva:x}", "disasm": elf.disasm(tva, 24)})
        if w == 0xD65F03C0:
            break
    deep["block_solid_chain"]["blockLegacy_callees"] = bl_callees

    # D4) Resolve FMOD PLT stubs in libminecraftpe.so and disassemble ALL their callers!
    # Parse DT_JMPREL (23) + DT_PLTRELSZ (2) -> map symbol_name -> GOT_va -> PLT_va -> callers!
    jmprel_va = (elf.dyn_tags.get(23) or [0])[0]
    pltrelsz = (elf.dyn_tags.get(2) or [0])[0]
    symtab_va = (elf.dyn_tags.get(6) or [0])[0]
    strtab_va = (elf.dyn_tags.get(5) or [0])[0]
    strsz = (elf.dyn_tags.get(10) or [0])[0]
    wanted_fmod = {
        "_ZN4FMOD6System9playSoundEPNS_5SoundEPNS_12ChannelGroupEbPPNS_7ChannelE",
        "_ZN4FMOD14ChannelControl15set3DAttributesEPK11FMOD_VECTORS3_",
        "_ZN4FMOD6System23set3DListenerAttributesEiPK11FMOD_VECTORS3_S3_S3_",
        "_ZN4FMOD6System11createSoundEPKcjP22FMOD_CREATESOUNDEXINFOPPNS_5SoundE",
        "_ZN4FMOD6System12createStreamEPKcjP22FMOD_CREATESOUNDEXINFOPPNS_5SoundE",
        "_ZN4FMOD5Sound7setModeEj",
        "_ZN4FMOD14ChannelControl7getModeEPj",
        "_ZN4FMOD6System21getMasterChannelGroupEPPNS_12ChannelGroupE",
        "_ZN4FMOD6System4initEijPv",
    }
    got_to_sym: Dict[int, str] = {}
    if jmprel_va and pltrelsz and symtab_va and strtab_va:
        joff = elf.va_to_off(jmprel_va)
        syoff = elf.va_to_off(symtab_va)
        stoff = elf.va_to_off(strtab_va)
        if joff is not None and syoff is not None and stoff is not None:
            st_buf = elf.mm[stoff : stoff + strsz]
            for pos in range(joff, joff + pltrelsz, 24):
                r_off, r_info, _add = struct.unpack_from("<QQq", elf.mm, pos)
                sym_idx = r_info >> 32
                st_name = struct.unpack_from("<I", elf.mm, syoff + sym_idx * 24)[0]
                end = st_buf.find(b"\x00", st_name)
                nm = st_buf[st_name:end].decode("utf-8", "replace")
                if nm in wanted_fmod:
                    got_to_sym[r_off] = nm
    # Map GOT -> PLT stub by scanning .plt section!
    sym_to_plt: Dict[str, int] = {}
    for sec in elf.sections:
        if sec["name"] == ".plt" and sec["size"]:
            pva = sec["addr"]
            poff = sec["offset"]
            for o in range(0, sec["size"] - 15, 4):
                w0, w1, _w2, w3 = struct.unpack_from("<4I", elf.mm, poff + o)
                # adrp x16, page ; ldr x17, [x16, #off] ; add x16, x16, #off ; br x17
                if (w0 & 0x9F00001F) == 0x90000010 and (w1 & 0xFFC003FF) == 0xF9400211 and w3 == 0xD61F0220:
                    immlo = (w0 >> 29) & 3
                    immhi = (w0 >> 5) & 0x7FFFF
                    imm = (immhi << 2) | immlo
                    if imm & (1 << 20):
                        imm -= 1 << 21
                    page = ((pva + o) & ~0xFFF) + (imm << 12)
                    ldr_off = ((w1 >> 10) & 0xFFF) * 8
                    got_addr = page + ldr_off
                    if got_addr in got_to_sym:
                        sym_to_plt[got_to_sym[got_addr]] = pva + o
    fmod_callers: Dict[str, Any] = {}
    for nm, plt_va in sorted(sym_to_plt.items()):
        callers = find_direct_callers(plt_va, 12)
        # Expand disassembly around each caller (36 instructions)
        rich = []
        for c in callers:
            cva = int(c["caller_va"], 16)
            rich.append({
                "caller_va": c["caller_va"],
                "kind": c["kind"],
                "disasm_around": elf.disasm(cva - 48, 30),
            })
        fmod_callers[nm] = {"plt_va": f"0x{plt_va:x}", "caller_count": len(callers), "callers": rich}
    deep["fmod_plt_callers"] = fmod_callers

    # D5) Dump ALL accepted hits of simulate_anchor_2660 so we can make resolveByAnchor unique (hits == 1)!
    # Re-collect all accepted anchor hits with next 8 insns after anchor
    all_acc = []
    core_tail = bytes([0xD0, 0x3B, 0xD5, 0xF3, 0x03, 0x00, 0xAA, 0xF4, 0x03, 0x01, 0x2A])
    for s in elf.exec_loads:
        buf = elf.mm[s["offset"] : s["offset"] + s["filesz"]]
        pos = 1
        while True:
            idx = buf.find(core_tail, pos)
            if idx < 0:
                break
            i = idx - 1
            pos = idx + 1
            if (buf[i] & 0xF0) != 0x50:
                continue
            if not (i + 28 <= len(buf) and buf[i+15] == 0xF9 and buf[i+19] == 0xF8 and buf[i+23] == 0xF9 and buf[i+27] == 0xF9):
                continue
            for back in (4, 8, 12, 16):
                if i < back + 4:
                    break
                ins = i - back
                if buf[ins + 3] == 0x91 and buf[ins] == 0xFD and (buf[ins + 1] & 0x03) == 0x03:
                    st = ins
                    pairs = 0
                    while st >= 4 and buf[st - 1] in (0xA9, 0x6D):
                        pairs += 1
                        st -= 4
                    if 2 <= pairs <= 12:
                        ava = s["vaddr"] + i
                        eva = s["vaddr"] + st
                        all_acc.append({
                            "entry": f"0x{eva:x}",
                            "anchor": f"0x{ava:x}",
                            "back": back,
                            "pairs": pairs,
                            "reg": f"0x{buf[i]:02X}",
                            "sub_sp_word": elf.disasm(ava - 4, 1),
                            "post_anchor_8": elf.disasm(ava + 12, 8),
                        })
                    break
    deep["all_21_accepted_anchors"] = all_acc

    return {
        "build_id": elf.build_id(),
        "comment": elf.comment(),
        "soname": soname,
        "needed": needed,
        "loads": elf.loads,
        "rela_count": elf.rela_count,
        "relr_count": elf.relr_count,
        "dt_flags_1": elf.dyn_tags.get(0x6FFFFFFB, []),
        "dt_aarch64_bti_plt": 0x70000001 in elf.dyn_tags,
        "dt_aarch64_pac_plt": 0x70000003 in elf.dyn_tags,
        "version_strings": sorted(ver_hits)[:30],
        "fmod_cpp_import_count": len(fmod_imports),
        "fmod_cpp_imports": fmod_imports,
        "fmod_c_imports": fmod_c_imports,
        "audio_imports": audio_imports,
        "bs_thunk_scan": bs_thunk_scan,
        "spzr_required_fmod_imports_present": {
            s: (s in fmod_imports)
            for s in (
                "_ZN4FMOD6System9playSoundEPNS_5SoundEPNS_12ChannelGroupEbPPNS_7ChannelE",
                "_ZN4FMOD14ChannelControl15set3DAttributesEPK11FMOD_VECTORS3_",
                "_ZN4FMOD6System23set3DListenerAttributesEiPK11FMOD_VECTORS3_S3_S3_",
                "_ZN4FMOD14ChannelControl7getModeEPj",
                "_ZN4FMOD5Sound7getNameEPci",
            )
        },
        "ns2660_pattern_tests": ns_tests,
        "rtti": rtti_out,
        "client_instance_slots_0_59": ci_slots,
        "client_update_discovery": ci_update_discovery,
        "actor_audit": actor_audit,
        "blocksource_audit": bs_audit,
        "deep": deep,
    }


def audit_generic_so(elf: Elf64) -> Dict[str, Any]:
    syms, needed, soname = elf.dynsyms()
    exports = [nm for nm, _i, shndx, _v, _s in syms if shndx != 0]
    interesting = [nm for nm in exports if any(k in nm for k in ("PL", "modmenu", "hook", "Gloss", "FMOD", "JNI_OnLoad"))]
    return {
        "build_id": elf.build_id(),
        "comment": elf.comment(),
        "soname": soname,
        "needed": needed,
        "loads": elf.loads,
        "export_count": len(exports),
        "interesting_exports": sorted(interesting)[:100],
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--zip-url", required=True)
    ap.add_argument("--workdir", type=Path, required=True)
    ap.add_argument("--output", type=Path, required=True)
    ap.add_argument("--summary", type=Path, required=True)
    args = ap.parse_args()

    args.workdir.mkdir(parents=True, exist_ok=True)
    zip_path = args.workdir / "26_62_lib.zip"
    dl_info = download_zip(args.zip_url, zip_path)

    extract_dir = args.workdir / "extracted"
    extract_dir.mkdir(parents=True, exist_ok=True)
    members = []
    with zipfile.ZipFile(zip_path, "r") as z:
        for zi in z.infolist():
            print(f"[zip] member: {zi.filename} ({zi.file_size:,} B)", flush=True)
            if zi.is_dir():
                continue
            z.extract(zi, extract_dir)
            fp = extract_dir / zi.filename
            members.append({
                "name": zi.filename,
                "size": zi.file_size,
                "sha256": sha256_file(fp),
                "path": fp,
            })

    report: Dict[str, Any] = {
        "archive": dl_info,
        "members": [{k: v for k, v in m.items() if k != "path"} for m in members],
        "libraries": {},
    }

    for m in members:
        fp: Path = m["path"]
        base = fp.name
        head = fp.open("rb").read(16)
        if head[:4] != b"\x7fELF":
            report["libraries"][m["name"]] = {"not_elf": True, "head_hex": head.hex()}
            continue
        if head[4] != 2:
            report["libraries"][m["name"]] = {"elf32": True, "ei_class": head[4]}
            continue
        elf = Elf64(fp)
        try:
            if base == "libminecraftpe.so":
                print(f"[audit] full AArch64 RE on {m['name']}...", flush=True)
                report["libraries"][m["name"]] = audit_minecraftpe(elf)
            elif "fmod" in base.lower():
                print(f"[audit] full FMOD ABI RE on {m['name']}...", flush=True)
                report["libraries"][m["name"]] = audit_fmod(elf)
            else:
                print(f"[audit] generic ELF audit on {m['name']}...", flush=True)
                report["libraries"][m["name"]] = audit_generic_so(elf)
        finally:
            elf.close()

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    # Build crisp diagnostic summary for console logs
    lines = ["# Bedrock 26.62 Full AArch64 RE Summary", ""]
    lines.append(f"- Archive: `{dl_info['name']}` ({dl_info['size']:,} B, sha256 `{dl_info['sha256']}`)")
    for m in report["members"]:
        lines.append(f"- Member: `{m['name']}` ({m['size']:,} B, sha256 `{m['sha256']}`)")

    for name, lib in report["libraries"].items():
        lines.append(f"\n## `{name}`")
        if "ns2660_pattern_tests" in lib:
            lines.append(f"- Build ID: `{lib['build_id']}` | Compiler: `{lib['comment']}`")
            lines.append(f"- Version strings: `{lib['version_strings']}`")
            lines.append(f"- PT_LOAD: `{[(x['vaddr'], x['filesz'], x['flags_str'], x['align']) for x in lib['loads']]}`")
            lines.append(f"- BTI_PLT={lib['dt_aarch64_bti_plt']} PAC_PLT={lib['dt_aarch64_pac_plt']} RELA={lib['rela_count']} RELR={lib['relr_count']}")
            lines.append(f"- FMOD C++ imports: {lib['fmod_cpp_import_count']} | C imports: {len(lib['fmod_c_imports'])}")
            lines.append(f"- Required SPZR FMOD imports: `{lib['spzr_required_fmod_imports_present']}`")
            lines.append("\n### SPZR Newer Support (26.60) Verbatim Pattern Results on 26.62")
            for pk, pv in lib["ns2660_pattern_tests"].items():
                if pk == "resolveByAnchor":
                    lines.append(f"- `resolveByAnchor`: raw={pv['raw_count']} accepted={pv['accepted_count']} resolved=`{pv['resolved']}`")
                    for rh in pv["raw_hits"]:
                        lines.append(f"  - anchor={rh['anchor_va']} entry={rh['entry_va']} reg={rh['tpidr_byte']} pairs={rh['pairs']} tail_ok={rh['tail_ok']} tail={rh['tail_b3']} accepted={rh['accepted']}")
                else:
                    lines.append(f"- `{pk}`: resolved=`{pv['resolved']}`")
                    for vv in pv["variants"]:
                        lines.append(f"  - variant[{vv['index']}]: hits={vv['hits']} vas={vv['vas']}")
            lines.append("\n### RTTI Primary Vtables (26.62)")
            for rk, rv in lib["rtti"].items():
                if rv["vtables"] or rv["zts"]:
                    lines.append(f"- `{rk}`: zts={rv['zts']} vtables={rv['vtables']}")
            lines.append("\n### Actor / LocalPlayer StateVector Auto-Decoder Simulation (26.62)")
            for ak, av in lib["actor_audit"].items():
                lines.append(f"- `{ak}` ({av['vtable']}): result=`{av['decode_sim']['result']}` pos_cands={av['decode_sim']['pos_cands']} confirms={av['decode_sim']['confirms']}")
            lines.append("\n### ClientInstance::update Discovery (26.62)")
            lines.append(f"- vtable_candidates: {len(lib['client_update_discovery']['vtable_candidates'])}")
            for vc in lib["client_update_discovery"]["vtable_candidates"][:8]:
                lines.append(f"  - slot {vc['slot']} ({vc['vtable_off']}) @ {vc['va']} sub_sp={vc['sub_sp']} tpidr={vc['has_tpidr']}")
            lines.append(f"- code_candidates: {len(lib['client_update_discovery']['code_candidates'])}")
            for cc in lib["client_update_discovery"]["code_candidates"][:12]:
                lines.append(f"  - entry {cc['entry_va']} (mrs {cc['mrs_va']}) vcall={cc['first_vcall_off']} ci_slots={cc.get('ci_vtable_slots')}")
            lines.append("\n### BlockSource Subclasses (26.62)")
            for sc in lib["blocksource_audit"].get("subclass_vtables", []):
                lines.append(f"- {sc}")
        elif "spzr_symbols_present" in lib:
            lines.append(f"- Build ID: `{lib['build_id']}` | Versions: `{lib['version_strings']}` | SPZR symbols: `{lib['spzr_symbols_present']}` | missing: `{lib['spzr_symbols_missing']}`")
            lines.append(f"- BTI={lib['dt_aarch64_bti_plt']} PAC={lib['dt_aarch64_pac_plt']} loads=`{[(x['vaddr'], x['flags_str'], x['align']) for x in lib['loads']]}`")
        else:
            lines.append(f"- `{lib}`")

    summary_txt = "\n".join(lines) + "\n"
    args.summary.write_text(summary_txt, encoding="utf-8")
    print("\n" + summary_txt, flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

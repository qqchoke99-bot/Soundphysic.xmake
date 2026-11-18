#!/usr/bin/env python3
"""Static AArch64 ELF audit for SPZR Newer Support (Minecraft Bedrock 1.26.60+).

Downloads or reads target libfmod.so and libminecraftpe.so into temporary disk
only (never committed), verifies FMOD DSP/Channel ABI exports, resolves primary
RTTI vtables (ClientInstance, BlockSource, Actor, Player, LocalPlayer), locates
and disassembles ClientInstance::update, ClientInstance::getRegion,
ClientInstance::getLocalPlayer, BlockSource::isSolidBlockingBlock, and
Actor::mStateVectorComponent, and verifies exact pattern uniqueness (hits == 1).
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
import urllib.request
from pathlib import Path
from typing import Dict, List, Optional, Tuple

try:
    from capstone import CS_ARCH_ARM64, CS_MODE_ARM, Cs
except ImportError:
    Cs = None  # type: ignore


UA = (
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
    "AppleWebKit/537.36 (KHTML, like Gecko) Chrome/128.0.0.0 Safari/537.36"
)


def resolve_mediafire_direct_url(page_url: str) -> str:
    def extract(doc: str) -> Optional[str]:
        # 1) data-scrambled-url (base64 direct download URL used by MediaFire)
        for m in re.finditer(r'data-scrambled-url=["\']([A-Za-z0-9+/=]{16,})["\']', doc):
            try:
                decoded = base64.b64decode(m.group(1)).decode("utf-8", errors="replace")
                if decoded.startswith("http"):
                    return decoded
            except Exception:
                pass
        # 2) Direct download*.mediafire.com URL anywhere in HTML/JS
        for pat in (
            r'id=["\']downloadButton["\'][^>]*href=["\'](https?://download[^"\']+)["\']',
            r'href=["\'](https?://download[^"\']+)["\'][^>]*id=["\']downloadButton["\']',
            r'(https?://download\d*\.mediafire\.com/[^\s"\'<>\\]+)',
        ):
            m = re.search(pat, doc, re.I)
            if m:
                return m.group(1).replace("&amp;", "&")
        # 3) Any base64 string inside JS decoding to https://download*.mediafire.com/...
        for m in re.finditer(r'["\'](aHR0cHM6Ly9kb3dubG9hZ[A-Za-z0-9+/=]+)["\']', doc):
            try:
                decoded = base64.b64decode(m.group(1)).decode("utf-8", errors="replace")
                if "mediafire.com/" in decoded:
                    return decoded
            except Exception:
                pass
        return None

    cookie_jar = "/tmp/mf_cookies.txt"
    html = subprocess.check_output(
        ["curl", "-sSL", "-c", cookie_jar, "-b", cookie_jar, "--retry", "3", "-A", UA, page_url],
    ).decode("utf-8", errors="replace")
    url = extract(html)
    if url:
        return url

    # Follow dynamic dkey reload link if MediaFire served a pre-landing page
    m2 = re.search(r'(https?://www\.mediafire\.com/file[^\s"\'<>]+dkey=[^\s"\'<>]+)', html)
    if m2:
        html2 = subprocess.check_output(
            [
                "curl",
                "-sSL",
                "-c",
                cookie_jar,
                "-b",
                cookie_jar,
                "--retry",
                "3",
                "-A",
                UA,
                m2.group(1).replace("&amp;", "&"),
            ],
        ).decode("utf-8", errors="replace")
        url = extract(html2)
        if url:
            return url

    # Fallback: render DOM via preinstalled headless Chrome on ubuntu-latest
    for chrome in ("google-chrome", "chromium-browser", "chromium"):
        res = subprocess.run(["which", chrome], capture_output=True)
        if res.returncode == 0:
            proc = subprocess.run(
                [
                    chrome,
                    "--headless=new",
                    "--no-sandbox",
                    "--disable-gpu",
                    "--disable-dev-shm-usage",
                    f"--user-agent={UA}",
                    "--virtual-time-budget=8000",
                    "--dump-dom",
                    page_url,
                ],
                capture_output=True,
                timeout=45,
            )
            dom = proc.stdout.decode("utf-8", errors="replace")
            url = extract(dom)
            if url:
                return url
            snippet = re.sub(r"\s+", " ", dom[:600])
            print(f"[dl] chrome dom len={len(dom)} head={snippet!r}", file=sys.stderr, flush=True)
            break

    dl_tags = re.findall(r"<a[^>]*download[^>]*>", html, re.I)[:5]
    raise RuntimeError(
        f"Could not extract direct link from {page_url} (html_len={len(html)}, tags={dl_tags!r})"
    )


def download_mediafire(page_url: str, dest: Path) -> Dict[str, object]:
    direct = resolve_mediafire_direct_url(page_url)
    print(f"[dl] {page_url} -> {dest.name} (direct host={direct.split('/')[2]})", flush=True)
    dest.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        [
            "curl",
            "-fsSL",
            "--retry",
            "4",
            "--retry-delay",
            "3",
            "-A",
            UA,
            "-o",
            str(dest),
            direct,
        ],
        check=True,
    )
    size = dest.stat().st_size
    h = hashlib.sha256()
    with dest.open("rb") as f:
        head = f.read(16)
        h.update(head)
        for chunk in iter(lambda: f.read(4 * 1024 * 1024), b""):
            h.update(chunk)
    if head[:4] != b"\x7fELF":
        raise RuntimeError(f"{dest.name} is not an ELF file (head={head!r})")
    return {"name": dest.name, "size": size, "sha256": h.hexdigest()}


class Elf64Image:
    PT_LOAD = 1
    PT_DYNAMIC = 2
    PT_NOTE = 4
    PF_X = 1
    PF_W = 2
    PF_R = 4
    SHT_SYMTAB = 2
    SHT_STRTAB = 3
    SHT_RELA = 4
    SHT_DYNSYM = 11
    SHT_RELR = 19
    R_AARCH64_RELATIVE = 1027

    def __init__(self, path: Path) -> None:
        self.path = path
        self.fh = path.open("rb")
        self.size = path.stat().st_size
        self.mm = mmap.mmap(self.fh.fileno(), 0, access=mmap.ACCESS_READ)
        hdr = self.mm[:64]
        assert hdr[:4] == b"\x7fELF" and hdr[4] == 2 and hdr[5] == 1, "Not ELF64 LE"
        (
            self.e_type,
            self.e_machine,
            _ver,
            self.e_entry,
            self.e_phoff,
            self.e_shoff,
            _flags,
            _ehsize,
            self.e_phentsize,
            self.e_phnum,
            self.e_shentsize,
            self.e_shnum,
            self.e_shstrndx,
        ) = struct.unpack_from("<HHIQQQIHHHHHH", hdr, 16)
        assert self.e_machine == 183, f"Expected EM_AARCH64 (183), got {self.e_machine}"

        self.loads: List[Dict[str, int]] = []
        self.phdrs: List[Dict[str, int]] = []
        for i in range(self.e_phnum):
            off = self.e_phoff + i * self.e_phentsize
            p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = (
                struct.unpack_from("<IIQQQQQQ", self.mm, off)
            )
            ph = {
                "type": p_type,
                "flags": p_flags,
                "offset": p_offset,
                "vaddr": p_vaddr,
                "filesz": p_filesz,
                "memsz": p_memsz,
                "align": p_align,
            }
            self.phdrs.append(ph)
            if p_type == self.PT_LOAD:
                self.loads.append(ph)

        self.sections: List[Dict[str, object]] = []
        self.sec_by_name: Dict[str, Dict[str, object]] = {}
        shstr = b""
        if self.e_shoff and self.e_shnum and self.e_shstrndx < self.e_shnum:
            s_off = self.e_shoff + self.e_shstrndx * self.e_shentsize
            _, _, _, _, sh_offset, sh_size, _, _, _, _ = struct.unpack_from(
                "<IIQQQQIIQQ", self.mm, s_off
            )
            shstr = self.mm[sh_offset : sh_offset + sh_size]
        for i in range(self.e_shnum):
            s_off = self.e_shoff + i * self.e_shentsize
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
            ) = struct.unpack_from("<IIQQQQIIQQ", self.mm, s_off)
            name = ""
            if shstr and sh_name < len(shstr):
                end = shstr.find(b"\x00", sh_name)
                name = shstr[sh_name : (end if end >= 0 else len(shstr))].decode(
                    "utf-8", errors="replace"
                )
            sec = {
                "idx": i,
                "name": name,
                "type": sh_type,
                "flags": sh_flags,
                "addr": sh_addr,
                "offset": sh_offset,
                "size": sh_size,
                "link": sh_link,
                "entsize": sh_entsize,
            }
            self.sections.append(sec)
            if name:
                self.sec_by_name[name] = sec

        # Map of vaddr -> target_vaddr for explicit R_AARCH64_RELATIVE entries
        self.rela_relative: Dict[int, int] = {}
        self.relr_count = 0
        self._load_relocations()

        self.cs = Cs(CS_ARCH_ARM64, CS_MODE_ARM) if Cs else None

    def close(self) -> None:
        try:
            self.mm.close()
        except BufferError:
            pass
        self.fh.close()

    def _decode_sleb128(self, buf: memoryview, pos: int) -> Tuple[int, int]:
        result = 0
        shift = 0
        while True:
            b = buf[pos]
            pos += 1
            result |= (b & 0x7F) << shift
            shift += 7
            if (b & 0x80) == 0:
                if shift < 64 and (b & 0x40):
                    result |= -(1 << shift)
                return result, pos

    def _decode_aps2(self, soff: int, ssz: int) -> None:
        mv = memoryview(self.mm)[soff : soff + ssz]
        if ssz < 8 or bytes(mv[:4]) != b"APS2":
            return
        pos = 4
        num_relocs, pos = self._decode_sleb128(mv, pos)
        offset, pos = self._decode_sleb128(mv, pos)
        RELOCATION_GROUPED_BY_INFO_FLAG = 1
        RELOCATION_GROUPED_BY_OFFSET_DELTA_FLAG = 2
        RELOCATION_GROUPED_BY_ADDEND_FLAG = 4
        RELOCATION_GROUP_HAS_ADDEND_FLAG = 8
        done = 0
        while done < num_relocs and pos < ssz:
            group_size, pos = self._decode_sleb128(mv, pos)
            group_flags, pos = self._decode_sleb128(mv, pos)
            group_off_delta = 0
            if group_flags & RELOCATION_GROUPED_BY_OFFSET_DELTA_FLAG:
                group_off_delta, pos = self._decode_sleb128(mv, pos)
            r_info = 0
            if group_flags & RELOCATION_GROUPED_BY_INFO_FLAG:
                r_info, pos = self._decode_sleb128(mv, pos)
            addend = 0
            has_addend = bool(group_flags & RELOCATION_GROUP_HAS_ADDEND_FLAG)
            grouped_addend = bool(group_flags & RELOCATION_GROUPED_BY_ADDEND_FLAG)
            if has_addend and grouped_addend:
                addend, pos = self._decode_sleb128(mv, pos)
            for _ in range(group_size):
                if group_flags & RELOCATION_GROUPED_BY_OFFSET_DELTA_FLAG:
                    offset += group_off_delta
                else:
                    d, pos = self._decode_sleb128(mv, pos)
                    offset += d
                if not (group_flags & RELOCATION_GROUPED_BY_INFO_FLAG):
                    r_info, pos = self._decode_sleb128(mv, pos)
                if has_addend and not grouped_addend:
                    d_add, pos = self._decode_sleb128(mv, pos)
                    addend += d_add
                if (r_info & 0xFFFFFFFF) == self.R_AARCH64_RELATIVE and has_addend:
                    self.rela_relative[offset & 0xFFFFFFFFFFFFFFFF] = addend & 0x00FFFFFFFFFFFFFF
            done += group_size

    def _load_relocations(self) -> None:
        SHT_ANDROID_REL = 0x60000001
        SHT_ANDROID_RELA = 0x60000002
        SHT_ANDROID_RELR = 0x6FFFFF00
        for sec in self.sections:
            stype = int(sec["type"])  # type: ignore
            soff = int(sec["offset"])  # type: ignore
            ssz = int(sec["size"])  # type: ignore
            if stype == self.SHT_RELA and ssz >= 24:
                mv = memoryview(self.mm)[soff : soff + ssz]
                for r_off, r_info, r_addend in struct.iter_unpack("<QQq", mv):
                    if (r_info & 0xFFFFFFFF) == self.R_AARCH64_RELATIVE:
                        self.rela_relative[r_off] = r_addend & 0x00FFFFFFFFFFFFFF
            elif stype in (SHT_ANDROID_REL, SHT_ANDROID_RELA) and ssz >= 8:
                self._decode_aps2(soff, ssz)
            elif stype in (self.SHT_RELR, SHT_ANDROID_RELR) and ssz >= 8:
                mv = memoryview(self.mm)[soff : soff + ssz]
                for (entry,) in struct.iter_unpack("<Q", mv):
                    if (entry & 1) == 0:
                        self.relr_count += 1
                    else:
                        self.relr_count += (entry >> 1).bit_count()

    def va_to_off(self, va: int) -> Optional[int]:
        for ld in self.loads:
            if ld["vaddr"] <= va < ld["vaddr"] + ld["filesz"]:
                return ld["offset"] + (va - ld["vaddr"])
        return None

    def off_to_va(self, off: int) -> Optional[int]:
        for ld in self.loads:
            if ld["offset"] <= off < ld["offset"] + ld["filesz"]:
                return ld["vaddr"] + (off - ld["offset"])
        return None

    def is_exec_va(self, va: int) -> bool:
        for ld in self.loads:
            if (ld["flags"] & self.PF_X) and ld["vaddr"] <= va < ld["vaddr"] + ld["filesz"]:
                return (va & 3) == 0
        return False

    def read_bytes(self, va: int, n: int) -> Optional[bytes]:
        off = self.va_to_off(va)
        if off is None or off + n > self.size:
            return None
        return self.mm[off : off + n]

    def read_u32(self, va: int) -> Optional[int]:
        off = self.va_to_off(va)
        if off is None or off + 4 > self.size:
            return None
        return struct.unpack_from("<I", self.mm, off)[0]

    def read_s64(self, va: int) -> Optional[int]:
        off = self.va_to_off(va)
        if off is None or off + 8 > self.size:
            return None
        return struct.unpack_from("<q", self.mm, off)[0]

    def read_ptr(self, va: int) -> Optional[int]:
        if va in self.rela_relative:
            return self.rela_relative[va] & 0x00FFFFFFFFFFFFFF
        off = self.va_to_off(va)
        if off is None or off + 8 > self.size:
            return None
        return struct.unpack_from("<Q", self.mm, off)[0] & 0x00FFFFFFFFFFFFFF

    def build_id(self) -> str:
        sec = self.sec_by_name.get(".note.gnu.build-id")
        if sec:
            off = int(sec["offset"])  # type: ignore
            sz = int(sec["size"])  # type: ignore
            if sz >= 16:
                namesz, descsz, ntype = struct.unpack_from("<III", self.mm, off)
                d_off = off + 12 + ((namesz + 3) & ~3)
                if ntype == 3 and d_off + descsz <= off + sz:
                    return self.mm[d_off : d_off + descsz].hex()
        return ""

    def comment(self) -> str:
        sec = self.sec_by_name.get(".comment")
        if not sec:
            return ""
        off = int(sec["offset"])  # type: ignore
        sz = min(int(sec["size"]), 512)  # type: ignore
        raw = self.mm[off : off + sz].replace(b"\x00", b" | ").strip(b" |")
        return raw.decode("utf-8", errors="replace")

    def dynamic_info(self) -> Tuple[List[str], str]:
        needed: List[str] = []
        soname = ""
        dyn = self.sec_by_name.get(".dynamic")
        dynstr_sec = self.sec_by_name.get(".dynstr")
        if not dyn or not dynstr_sec:
            return needed, soname
        dstr = self.mm[
            int(dynstr_sec["offset"]) : int(dynstr_sec["offset"]) + int(dynstr_sec["size"])  # type: ignore
        ]
        doff = int(dyn["offset"])  # type: ignore
        dsz = int(dyn["size"])  # type: ignore
        for d_tag, d_val in struct.iter_unpack("<qQ", memoryview(self.mm)[doff : doff + dsz]):
            if d_tag == 0:
                break
            if d_tag in (1, 14) and d_val < len(dstr):
                end = dstr.find(b"\x00", d_val)
                s = dstr[d_val : (end if end >= 0 else len(dstr))].decode("utf-8", errors="replace")
                if d_tag == 1:
                    needed.append(s)
                else:
                    soname = s
        return needed, soname

    def dynsyms(self) -> Dict[str, Tuple[int, int, int]]:
        """name -> (st_value, st_size, st_shndx)"""
        out: Dict[str, Tuple[int, int, int]] = {}
        ds = self.sec_by_name.get(".dynsym")
        dstr_sec = self.sec_by_name.get(".dynstr")
        if not ds or not dstr_sec:
            return out
        dstr = self.mm[
            int(dstr_sec["offset"]) : int(dstr_sec["offset"]) + int(dstr_sec["size"])  # type: ignore
        ]
        soff = int(ds["offset"])  # type: ignore
        ssz = int(ds["size"])  # type: ignore
        for st_name, st_info, _other, st_shndx, st_value, st_size in struct.iter_unpack(
            "<IBBHQQ", memoryview(self.mm)[soff : soff + ssz]
        ):
            if st_name == 0 or st_name >= len(dstr):
                continue
            end = dstr.find(b"\x00", st_name)
            name = dstr[st_name : (end if end >= 0 else len(dstr))].decode(
                "utf-8", errors="replace"
            )
            out[name] = (st_value, st_size, st_shndx)
        return out

    def disasm(self, va: int, count: int = 12) -> List[str]:
        raw = self.read_bytes(va, count * 4)
        if not raw:
            return ["<unmapped>"]
        lines: List[str] = []
        if self.cs:
            for ins in self.cs.disasm(raw, va):
                w = struct.unpack_from("<I", ins.bytes, 0)[0]
                bhex = " ".join(f"{b:02X}" for b in ins.bytes)
                lines.append(f"0x{ins.address:08x}: {bhex} ({w:08x})  {ins.mnemonic} {ins.op_str}")
        else:
            for i in range(0, len(raw), 4):
                w = struct.unpack_from("<I", raw, i)[0]
                bhex = " ".join(f"{b:02X}" for b in raw[i : i + 4])
                lines.append(f"0x{va + i:08x}: {bhex} ({w:08x})")
        return lines

    def scan_ida_pattern(self, pattern: str, max_hits: int = 8) -> Tuple[int, List[int]]:
        vals: List[int] = []
        masks: List[int] = []
        for tok in pattern.split():
            if tok in ("?", "??"):
                vals.append(0)
                masks.append(0)
            else:
                vals.append(int(tok, 16))
                masks.append(0xFF)
        n = len(vals)
        # Find longest contiguous exact-byte run for fast mmap.find
        best_start, best_len = 0, 0
        cur_start, cur_len = 0, 0
        for idx, m in enumerate(masks):
            if m == 0xFF:
                if cur_len == 0:
                    cur_start = idx
                cur_len += 1
                if cur_len > best_len:
                    best_start, best_len = cur_start, cur_len
            else:
                cur_len = 0
        assert best_len > 0, f"Pattern has no exact bytes: {pattern}"
        needle = bytes(vals[best_start : best_start + best_len])
        check_pairs = [
            (i, vals[i])
            for i in range(n)
            if masks[i] == 0xFF and not (best_start <= i < best_start + best_len)
        ]

        total = 0
        hits: List[int] = []
        mm = self.mm
        for ld in self.loads:
            if not (ld["flags"] & self.PF_X):
                continue
            seg_start = ld["offset"]
            seg_end = seg_start + ld["filesz"]
            pos = seg_start + best_start
            limit = seg_end - (n - best_start)
            while pos <= limit:
                found = mm.find(needle, pos, seg_end)
                if found < 0 or found > limit:
                    break
                base = found - best_start
                ok = True
                for off_i, val_i in check_pairs:
                    if mm[base + off_i] != val_i:
                        ok = False
                        break
                if ok:
                    total += 1
                    if len(hits) < max_hits:
                        hits.append(ld["vaddr"] + (base - seg_start))
                pos = found + 1
        return total, hits

    def build_ptr_index(self, targets: set[int]) -> Dict[int, List[int]]:
        """Single fast pass over relocations + writable segments: target_va -> [slot_va, ...]."""
        result: Dict[int, List[int]] = {t: [] for t in targets}
        if not targets:
            return result
        # 1) Explicit R_AARCH64_RELATIVE map (already untagged to low 56 bits; also check low 32 bits)
        low32_map: Dict[int, List[int]] = {}
        for t in targets:
            low32_map.setdefault(t & 0xFFFFFFFF, []).append(t)
        for slot_va, tgt_va in self.rela_relative.items():
            if tgt_va in result:
                result[tgt_va].append(slot_va)
            else:
                lo = tgt_va & 0xFFFFFFFF
                if lo in low32_map:
                    for t in low32_map[lo]:
                        if (tgt_va & 0x0000FFFFFFFFFFFF) == t:
                            result[t].append(slot_va)
        # 2) Direct 8-byte aligned low-32-bit match in writable PT_LOADs (only when RELA is absent or small target set)
        if len(self.rela_relative) < 1000 or len(targets) <= 16:
            for ld in self.loads:
                if not (ld["flags"] & self.PF_W):
                    continue
                base_off = ld["offset"]
                base_va = ld["vaddr"]
                fsz = ld["filesz"] & ~7
                for t in targets:
                    needle4 = struct.pack("<I", t & 0xFFFFFFFF)
                    pos = base_off
                    end = base_off + fsz
                    while pos + 8 <= end:
                        f = self.mm.find(needle4, pos, end - 4)
                        if f < 0:
                            break
                        if ((f - base_off) & 7) == 0:
                            full = struct.unpack_from("<Q", self.mm, f)[0]
                            if (full & 0x0000FFFFFFFFFFFF) == t:
                                sva = base_va + (f - base_off)
                                if sva not in result[t]:
                                    result[t].append(sva)
                        pos = f + 4
        for t in result:
            result[t].sort()
        return result

    def find_rtti_vtables(self, mangled_type_names: List[str]) -> Dict[str, Dict[str, object]]:
        """Find _ZTS, _ZTI, and all _ZTV sub-vtables for each Itanium mangled type name."""
        zts_map: Dict[str, List[int]] = {}
        all_zts: set[int] = set()
        for tname in mangled_type_names:
            needle = tname.encode("ascii") + b"\x00"
            vas: List[int] = []
            for ld in self.loads:
                if ld["flags"] & self.PF_W:
                    continue
                pos = ld["offset"]
                end = pos + ld["filesz"]
                while pos < end:
                    f = self.mm.find(needle, pos, end)
                    if f < 0:
                        break
                    # Ensure exact start: byte before is NOT an ASCII digit or identifier letter
                    prev = self.mm[f - 1] if f > 0 else 0
                    if prev == 0 or not (
                        (48 <= prev <= 57) or (65 <= prev <= 90) or (97 <= prev <= 122) or prev == 95
                    ):
                        va = ld["vaddr"] + (f - ld["offset"])
                        vas.append(va)
                        all_zts.add(va)
                    pos = f + 1
            zts_map[tname] = vas

        zts_refs = self.build_ptr_index(all_zts)
        # typeinfo object has [vptr_to_cxxabiv1_class_type_info, ptr_to_ZTS, ...]
        zti_by_type: Dict[str, List[int]] = {}
        all_zti: set[int] = set()
        for tname, zts_vas in zts_map.items():
            ztis: List[int] = []
            for zva in zts_vas:
                for ref_va in zts_refs.get(zva, []):
                    cand_zti = ref_va - 8
                    vptr = self.read_ptr(cand_zti)
                    if vptr is not None and vptr != 0:
                        ztis.append(cand_zti)
                        all_zti.add(cand_zti)
            zti_by_type[tname] = ztis

        zti_refs = self.build_ptr_index(all_zti)
        out: Dict[str, Dict[str, object]] = {}
        for tname in mangled_type_names:
            vtables: List[Dict[str, object]] = []
            for zti in zti_by_type.get(tname, []):
                for ref_va in zti_refs.get(zti, []):
                    # In a vtable prefix: [offset_to_top (s64), typeinfo_ptr (u64), fn0, fn1, ...]
                    off_to_top = self.read_s64(ref_va - 8)
                    vtable_va = ref_va + 8
                    fn0 = self.read_ptr(vtable_va)
                    fn1 = self.read_ptr(vtable_va + 8)
                    if off_to_top is None or fn0 is None or fn1 is None:
                        continue
                    # Offset-to-top is small negative or 0; fn0 or fn1 is executable (or pure virtual)
                    if -0x10000 <= off_to_top <= 0 and (
                        self.is_exec_va(fn0) or self.is_exec_va(fn1)
                    ):
                        # Count consecutive executable slots
                        slots: List[int] = []
                        for si in range(260):
                            fp = self.read_ptr(vtable_va + si * 8)
                            if fp is None or (fp != 0 and not self.is_exec_va(fp)):
                                break
                            # Stop if we hit next vtable's offset_to_top (0) + zti ptr
                            if fp == 0:
                                nxt = self.read_ptr(vtable_va + (si + 1) * 8)
                                if nxt is not None and not self.is_exec_va(nxt) and nxt != 0:
                                    break
                            slots.append(fp)
                        if len(slots) >= 3:
                            vtables.append(
                                {
                                    "vtable_va": f"0x{vtable_va:x}",
                                    "offset_to_top": off_to_top,
                                    "slot_count": len(slots),
                                    "slots": slots,
                                }
                            )
            # Sort primary (offset_to_top == 0, largest slot_count) first
            vtables.sort(key=lambda v: (v["offset_to_top"] != 0, -int(v["slot_count"])))  # type: ignore
            out[tname] = {
                "zts": [f"0x{x:x}" for x in zts_map[tname]],
                "zti": [f"0x{x:x}" for x in zti_by_type[tname]],
                "vtables": [
                    {k: v for k, v in vt.items() if k != "slots"} for vt in vtables[:8]
                ],
                "_raw_vtables": vtables[:8],
            }
        return out


SPZR_FMOD_SYMBOLS = [
    "_ZN4FMOD6System9createDSPEPK20FMOD_DSP_DESCRIPTIONPPNS_3DSPE",
    "_ZN4FMOD14ChannelControl6addDSPEiPNS_3DSPE",
    "_ZN4FMOD14ChannelControl9removeDSPEPNS_3DSPE",
    "_ZN4FMOD3DSP7releaseEv",
    "_ZN4FMOD6System7lockDSPEv",
    "_ZN4FMOD6System9unlockDSPEv",
    "_ZN4FMOD14ChannelControl9isPlayingEPb",
    "_ZN4FMOD14ChannelControl9getPausedEPb",
    "_ZN4FMOD6System17getSoftwareFormatEPiP16FMOD_SPEAKERMODES1_",
    "_ZN4FMOD6System21getMasterChannelGroupEPPNS_12ChannelGroupE",
    "_ZN4FMOD14ChannelControl8setPitchEf",
    "_ZN4FMOD14ChannelControl8getPitchEPf",
    "_ZN4FMOD14ChannelControl15get3DAttributesEP11FMOD_VECTORS2_",
    "_ZN4FMOD6System9playSoundEPNS_5SoundEPNS_12ChannelGroupEbPPNS_7ChannelE",
    "_ZN4FMOD14ChannelControl7getModeEPj",
    "_ZN4FMOD5Sound7getNameEPci",
    "_ZN4FMOD14ChannelControl15set3DAttributesEPK11FMOD_VECTORS3_",
    "_ZN4FMOD6System23set3DListenerAttributesEiPK11FMOD_VECTORS3_S3_S3_",
    "_ZN4FMOD6System10getVersionEPj",
    "_ZN4FMOD6System10getVersionEPjS1_",
]


def audit_libfmod(path: Path) -> Dict[str, object]:
    elf = Elf64Image(path)
    try:
        needed, soname = elf.dynamic_info()
        syms = elf.dynsyms()
        sym_report: Dict[str, object] = {}
        hooked = {
            "_ZN4FMOD6System9playSoundEPNS_5SoundEPNS_12ChannelGroupEbPPNS_7ChannelE",
            "_ZN4FMOD14ChannelControl15set3DAttributesEPK11FMOD_VECTORS3_",
            "_ZN4FMOD6System23set3DListenerAttributesEiPK11FMOD_VECTORS3_S3_S3_",
            "_ZN4FMOD6System9createDSPEPK20FMOD_DSP_DESCRIPTIONPPNS_3DSPE",
            "_ZN4FMOD6System10getVersionEPj",
            "_ZN4FMOD6System10getVersionEPjS1_",
        }
        for s in SPZR_FMOD_SYMBOLS:
            if s in syms and syms[s][2] != 0:
                va, sz, _ = syms[s]
                entry: Dict[str, object] = {"present": True, "va": f"0x{va:x}", "size": sz}
                if s in hooked:
                    entry["disasm"] = elf.disasm(va, min(max(sz // 4, 6), 16))
                sym_report[s] = entry
            else:
                sym_report[s] = {"present": False}

        # Follow createDSP branch target to inspect pluginSdkVersion and sizeof(DspDescription)
        create_callee_disasm: List[str] = []
        cdsp = syms.get("_ZN4FMOD6System9createDSPEPK20FMOD_DSP_DESCRIPTIONPPNS_3DSPE")
        if cdsp and cdsp[2] != 0:
            raw = elf.read_bytes(cdsp[0], max(cdsp[1], 64))
            if raw:
                for off in range(0, len(raw), 4):
                    w = struct.unpack_from("<I", raw, off)[0]
                    if (w & 0x7C000000) == 0x14000000:  # B or BL
                        imm26 = w & 0x03FFFFFF
                        if imm26 & (1 << 25):
                            imm26 -= 1 << 26
                        target = cdsp[0] + off + imm26 * 4
                        create_callee_disasm = elf.disasm(target, 28)
                        break

        # Search FMOD version strings
        raw_all = bytes(elf.mm[:])
        ver_strings = sorted(
            set(
                m.decode("ascii", errors="replace")
                for m in re.findall(rb"\b2\.0[0-9]\.[0-9]{2}\b", raw_all)
            )
        )

        return {
            "build_id": elf.build_id(),
            "comment": elf.comment(),
            "soname": soname,
            "needed": needed,
            "loads": [
                {
                    "vaddr": f"0x{l['vaddr']:x}",
                    "filesz": f"0x{l['filesz']:x}",
                    "flags": l["flags"],
                    "align": f"0x{l['align']:x}",
                }
                for l in elf.loads
            ],
            "version_strings": ver_strings[:20],
            "symbols": sym_report,
            "createDSP_callee_disasm": create_callee_disasm,
        }
    finally:
        elf.close()


def make_arm64_sig(elf: Elf64Image, va: int, n_insns: int) -> str:
    """Create a relocation-safe AArch64 IDA byte pattern masking immediate offsets on
    PC-relative and struct-offset instructions while keeping opcodes and fixed registers."""
    raw = elf.read_bytes(va, n_insns * 4)
    assert raw is not None
    tokens: List[str] = []
    for i in range(0, len(raw), 4):
        b0, b1, b2, b3 = raw[i], raw[i + 1], raw[i + 2], raw[i + 3]
        w = struct.unpack_from("<I", raw, i)[0]
        # Exact instructions to preserve fully:
        # MOV reg, reg (AA/2A with 03 in b1), MRS TPIDR_EL0 (D5 3B D0 xx), MOV X29, SP (FD 03 00 91),
        # RET (C0 03 5F D6), BTI/PAC (D5 03 2x xx), BR Xn (D6 1F 0x xx)
        if (
            w == 0x910003FD  # mov x29, sp
            or (w & 0xFFFFFFE0) == 0xD53BD040  # mrs xN, tpidr_el0
            or (w & 0x7FE0FFE0) == 0x2A0003E0  # mov x/wD, x/wM
            or w in (0xD503233F, 0xD503245F, 0xD503249F, 0xD65F03C0)
            or (w & 0xFFFFFC1F) == 0xD61F0000  # br xN
        ):
            tokens.extend([f"{b0:02X}", f"{b1:02X}", f"{b2:02X}", f"{b3:02X}"])
        else:
            # Wildcard low 3 bytes, keep top opcode byte
            tokens.extend(["?", "?", "?", f"{b3:02X}"])
    return " ".join(tokens)


def find_blocksource_blockpos_thunks(elf: Elf64Image) -> List[Dict[str, object]]:
    """Scan executable segments for all short BlockSource vtable thunks taking
    (void* this, BlockPos const& pos) and forwarding (this, pos.x, pos.y, pos.z) via BR xN."""
    results: List[Dict[str, object]] = []
    # Every such thunk ends with `BR Xn` (0xD61F0000 | (rn << 5)): byte[2] in 0x00..0x03, byte[3] == 0xD6
    # and within the preceding 5 instructions has `LDR Xv, [X0]` (0xF9400000 | rv) +
    # `LDP Wa, Wb, [X1, ...]` (opcode top byte 0x29) + `LDR Wc, [X1, ...]` (0xB9400xxx) +
    # `LDR Xn, [Xv, #voff]` (0xF94xxxxx).
    for ld in elf.loads:
        if not (ld["flags"] & elf.PF_X):
            continue
        seg_off = ld["offset"]
        seg_end = seg_off + ld["filesz"]
        seg_va = ld["vaddr"]
        # Fast search for `0xF9400008` (LDR X8, [X0]) and `0xF9400009` (LDR X9, [X0])
        for ldr_vtable in (b"\x08\x00\x40\xf9", b"\x09\x00\x40\xf9", b"\x10\x00\x40\xf9"):
            pos = seg_off
            while pos + 32 <= seg_end:
                f = elf.mm.find(ldr_vtable, pos, seg_end - 24)
                if f < 0:
                    break
                if ((f - seg_off) & 3) == 0 and f >= seg_off + 12:
                    # Check up to 3 insns before and 8 insns after `LDR Xv, [X0]`
                    pre = struct.unpack_from("<3I", elf.mm, f - 12)
                    words = struct.unpack_from("<8I", elf.mm, f)
                    has_ldp_x1 = False
                    has_ldr_w_x1 = False
                    voff = None
                    br_idx = None
                    vreg = words[0] & 0x1F
                    first_rel = 0
                    # Walk backwards over contiguous [X1] loads or BTI C
                    for bk in (2, 1, 0):
                        pw = pre[bk]
                        if (pw & 0xFFC003E0) == 0x29400020:
                            has_ldp_x1 = True
                            first_rel = bk - 3
                        elif (pw & 0xFFC003E0) == 0xB9400020:
                            has_ldr_w_x1 = True
                            first_rel = bk - 3
                        elif pw in (0xD503245F, 0xD503233F):
                            first_rel = bk - 3
                            break
                        else:
                            break
                    for k in range(1, 8):
                        wk = words[k]
                        # LDP Wt1, Wt2, [X1, #imm]
                        if (wk & 0xFFC003E0) == 0x29400020:
                            has_ldp_x1 = True
                        # LDR Wt, [X1, #imm]
                        elif (wk & 0xFFC003E0) == 0xB9400020:
                            has_ldr_w_x1 = True
                        # LDR Xfn, [Xvreg, #uimm12*8]
                        elif (wk & 0xFFC003E0) == (0xF9400000 | (vreg << 5)):
                            voff = ((wk >> 10) & 0xFFF) * 8
                        # BR Xn
                        elif (wk & 0xFFFFFC1F) == 0xD61F0000:
                            br_idx = k
                            break
                        # Stop on RET or BL or STP
                        elif wk == 0xD65F03C0 or (wk & 0xFC000000) == 0x94000000:
                            break
                    if has_ldp_x1 and has_ldr_w_x1 and voff is not None and br_idx is not None:
                        start_off = f + first_rel * 4
                        thunk_va = seg_va + (start_off - seg_off)
                        n_words = ((f + (br_idx + 1) * 4) - start_off) // 4
                        exact_bytes = " ".join(
                            f"{b:02X}" for b in elf.mm[start_off : start_off + n_words * 4]
                        )
                        results.append(
                            {
                                "thunk_va": f"0x{thunk_va:x}",
                                "vtable_offset": f"0x{voff:x}",
                                "vtable_slot": voff // 8,
                                "insn_count": n_words,
                                "exact_bytes": exact_bytes,
                                "disasm": elf.disasm(thunk_va, n_words),
                            }
                        )
                pos = f + 4
    # Deduplicate by thunk_va
    seen = set()
    uniq = []
    for r in results:
        if r["thunk_va"] not in seen:
            seen.add(r["thunk_va"])
            uniq.append(r)
    uniq.sort(key=lambda r: int(r["vtable_slot"]))  # type: ignore
    return uniq


def scan_client_update_anchors(elf: Elf64Image) -> List[Dict[str, object]]:
    """Find functions with MRS Xn, TPIDR_EL0 + MOV X19, X0 + MOV W20, W1 (any Xn)
    and also generalized MOV Xcallee, X0 + MOV Wcallee, W1 near MRS Xn, TPIDR_EL0."""
    out: List[Dict[str, object]] = []
    # Exact MOV X19, X0; MOV W20, W1 = f3 03 00 aa f4 03 01 2a
    needle = bytes([0xF3, 0x03, 0x00, 0xAA, 0xF4, 0x03, 0x01, 0x2A])
    for ld in elf.loads:
        if not (ld["flags"] & elf.PF_X):
            continue
        s_off = ld["offset"]
        s_end = s_off + ld["filesz"]
        s_va = ld["vaddr"]
        pos = s_off + 64
        while pos + 32 <= s_end:
            f = elf.mm.find(needle, pos, s_end - 32)
            if f < 0:
                break
            if ((f - s_off) & 3) == 0:
                prev_w = struct.unpack_from("<I", elf.mm, f - 4)[0]
                if (prev_w & 0xFFFFFFE0) == 0xD53BD040:  # MRS Xn, TPIDR_EL0
                    tpidr_reg = prev_w & 0x1F
                    # Walk back to function entry
                    cur = f - 8
                    entry = None
                    store_pairs = 0
                    for _ in range(20):
                        if cur < s_off:
                            break
                        w = struct.unpack_from("<I", elf.mm, cur)[0]
                        b3 = w >> 24
                        if w == 0x910003FD:  # MOV X29, SP
                            cur -= 4
                            continue
                        if b3 in (0xA9, 0x6D):  # STP x/d
                            store_pairs += 1
                            entry = cur
                            cur -= 4
                            continue
                        if b3 == 0xD1 and (w & 0x3FF) == 0x3FF:  # SUB SP, SP, #imm
                            entry = cur
                            cur -= 4
                            continue
                        if w in (0xD503233F, 0xD503245F):  # PACIASP / BTI C
                            entry = cur
                            cur -= 4
                            continue
                        break
                    tail = struct.unpack_from("<4I", elf.mm, f + 8)
                    tail_b3 = [f"{(tw >> 24):02X}" for tw in tail]
                    if entry is not None and store_pairs >= 4:
                        eva = s_va + (entry - s_off)
                        # Count matching tail bytes against 1.26.52's [F9, F8, F9, F9]
                        score = sum(
                            1 for a, b in zip(tail_b3, ["F9", "F8", "F9", "F9"]) if a == b
                        )
                        if score >= 3 or tail_b3[:2] == ["F9", "F8"]:
                            out.append(
                                {
                                    "entry_va": f"0x{eva:x}",
                                    "anchor_va": f"0x{s_va + (f - 4 - s_off):x}",
                                    "tpidr_reg": f"x{tpidr_reg}",
                                    "store_pairs": store_pairs,
                                    "tail_b3": tail_b3,
                                    "tail_score": score,
                                    "disasm": elf.disasm(eva, 22),
                                }
                            )
            pos = f + 4
    out.sort(key=lambda x: (-int(x["tail_score"]), -int(x["store_pairs"])))  # type: ignore
    return out[:25]


def find_actor_state_vector_getters(
    elf: Elf64Image, vtable_slots: List[int]
) -> List[Dict[str, object]]:
    """Inspect an Actor/Player/LocalPlayer primary vtable for getPosition() / getPosPrev()
    and every short getter loading a component pointer from [X0, #imm]."""
    getters: List[Dict[str, object]] = []
    for idx, fn_va in enumerate(vtable_slots):
        if not fn_va or not elf.is_exec_va(fn_va):
            continue
        raw = elf.read_bytes(fn_va, 24)
        if not raw:
            continue
        ws = list(struct.unpack_from("<6I", raw, 0))
        # Skip optional BTI C
        k = 1 if ws[0] == 0xD503245F else 0
        w0 = ws[k]
        w1 = ws[k + 1]
        w2 = ws[k + 2]
        # Pattern A: LDR X0, [X0, #imm]; RET  -> returns *(Vec3**)(this + imm) == &comp->mPos
        if (w0 & 0xFFC003FF) == 0xF9400000 and w1 == 0xD65F03C0:
            imm = ((w0 >> 10) & 0xFFF) * 8
            getters.append(
                {
                    "slot": idx,
                    "vtable_off": f"0x{idx * 8:x}",
                    "fn_va": f"0x{fn_va:x}",
                    "kind": "ldr_x0_x0_imm_ret",
                    "field_offset": f"0x{imm:x}",
                    "disasm": elf.disasm(fn_va, k + 2),
                }
            )
        # Pattern B: LDR Xn, [X0, #imm]; ADD X0, Xn, #suboff; RET -> e.g. getPosPrev (+0xC) or getPosDelta (+0x18)
        elif (
            (w0 & 0xFFC003E0) == 0xF9400000
            and (w1 & 0xFFC0001F) == 0x91000000
            and ((w1 >> 5) & 0x1F) == (w0 & 0x1F)
            and w2 == 0xD65F03C0
        ):
            imm = ((w0 >> 10) & 0xFFF) * 8
            add_imm = (w1 >> 10) & 0xFFF
            getters.append(
                {
                    "slot": idx,
                    "vtable_off": f"0x{idx * 8:x}",
                    "fn_va": f"0x{fn_va:x}",
                    "kind": f"ldr_xn_x0_imm_add_0x{add_imm:x}_ret",
                    "field_offset": f"0x{imm:x}",
                    "add_imm": f"0x{add_imm:x}",
                    "disasm": elf.disasm(fn_va, k + 3),
                }
            )
        # Pattern C: ADD X0, X0, #imm; RET (inline subobject/Vec3)
        elif (w0 & 0xFFC003FF) == 0x91000000 and w1 == 0xD65F03C0:
            imm = (w0 >> 10) & 0xFFF
            getters.append(
                {
                    "slot": idx,
                    "vtable_off": f"0x{idx * 8:x}",
                    "fn_va": f"0x{fn_va:x}",
                    "kind": "add_x0_x0_imm_ret",
                    "field_offset": f"0x{imm:x}",
                    "disasm": elf.disasm(fn_va, k + 2),
                }
            )
        # Pattern D: LDR Xn, [X0, #imm]; LDR X0, [Xn, #sub]; RET
        elif (
            (w0 & 0xFFC003E0) == 0xF9400000
            and (w1 & 0xFFC0001F) == 0xF9400000
            and ((w1 >> 5) & 0x1F) == (w0 & 0x1F)
            and w2 == 0xD65F03C0
        ):
            imm = ((w0 >> 10) & 0xFFF) * 8
            sub = ((w1 >> 10) & 0xFFF) * 8
            getters.append(
                {
                    "slot": idx,
                    "vtable_off": f"0x{idx * 8:x}",
                    "fn_va": f"0x{fn_va:x}",
                    "kind": f"ldr_xn_x0_imm_ldr_0x{sub:x}_ret",
                    "field_offset": f"0x{imm:x}",
                    "sub_offset": f"0x{sub:x}",
                    "disasm": elf.disasm(fn_va, k + 3),
                }
            )
    return getters


def audit_libminecraftpe(path: Path) -> Dict[str, object]:
    elf = Elf64Image(path)
    try:
        print("[mc] parsing dynamic info & symbols...", flush=True)
        needed, soname = elf.dynamic_info()
        syms = elf.dynsyms()
        fmod_imports = sorted(k for k, v in syms.items() if k.startswith("_ZN4FMOD") and v[2] == 0)

        # Find embedded version strings across readable PT_LOADs (including merged R+X .rodata)
        print("[mc] scanning version strings...", flush=True)
        ver_hits: set[str] = set()
        for ld in elf.loads:
            if ld["flags"] & elf.PF_W:
                continue
            ro_end = min(ld["filesz"], 0x6000000)  # .rodata sits in the first ~96 MiB
            pos = ld["offset"]
            end = ld["offset"] + ro_end
            for pat in (
                rb"\x00(1\.26\.[0-9]{1,3}(?:\.[0-9]{1,3})?)\x00",
                rb"\x00(26\.[0-9]{1,3}(?:\.[0-9]{1,3})?)\x00",
                rb"\x00(1\.21\.[0-9]{1,3}(?:\.[0-9]{1,3})?)\x00",
            ):
                for m in re.finditer(pat, elf.mm[pos:end]):
                    ver_hits.add(m.group(1).decode("ascii", errors="replace"))

        # 1) Test existing 1.26.52 AND candidate 26.60+ patterns
        print("[mc] testing 1.26.52 + candidate 26.60+ signatures...", flush=True)
        og_patterns = {
            "ClientUpdate_7pair_x25": (
                "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
                "FD 03 00 91 ? ? ? D1 59 D0 3B D5 F3 03 00 AA F4 03 01 2A "
                "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9"
            ),
            "ClientUpdate_6pair_anyTpidr": (
                "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
                "FD 03 00 91 ? ? ? D1 ? D0 3B D5 F3 03 00 AA F4 03 01 2A "
                "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9"
            ),
            "ClientUpdate_5pair_2660_exact": (
                "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
                "FD 03 00 91 ? ? ? D1 57 D0 3B D5 F3 03 00 AA F4 03 01 2A "
                "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9"
            ),
            "ClientUpdate_5pair_anyTpidr": (
                "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
                "FD 03 00 91 ? ? ? D1 ? D0 3B D5 F3 03 00 AA F4 03 01 2A "
                "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9"
            ),
            "ClientUpdate_Anchor_anyTpidr_tail4": (
                "FD 03 00 91 ? ? ? D1 ? D0 3B D5 F3 03 00 AA F4 03 01 2A "
                "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9"
            ),
            "ClientUpdate_Anchor_anyTpidr_blr": (
                "FD 03 00 91 ? ? ? D1 ? D0 3B D5 F3 03 00 AA F4 03 01 2A "
                "? ? ? F9 ? ? ? F8 08 00 40 F9 ? ? ? F9 00 01 3F D6"
            ),
            "GetLocalPlayer_2652": (
                "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 53 D0 3B D5 E8 03 00 AA "
                "? ? ? 91 ? ? ? F9 ? ? ? 91 ? ? ? F8 ? ? ? 95 ? ? ? 91 ? ? ? 95 "
                "? ? ? 36 ? ? ? 91 ? ? ? 52 ? ? ? 94"
            ),
            "GetLocalPlayer_anyTpidr_anyBl": (
                "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 ? D0 3B D5 E8 03 00 AA "
                "? ? ? 91 ? ? ? F9 ? ? ? 91 ? ? ? F8 ? ? ? ? ? ? ? 91 ? ? ? ? "
                "? ? ? 36 ? ? ? 91 21 00 80 52"
            ),
            "BlockSolid_2652": "? ? ? F9 ? ? ? B9 ? ? ? 29 ? ? ? F9 E1 03 08 2A",
            "BlockSolid_2660_with_br": "? ? 40 F9 ? ? 40 B9 ? ? 40 29 ? ? ? F9 E1 03 08 2A ? ? 1F D6",
        }
        og_results: Dict[str, object] = {}
        for pname, pat in og_patterns.items():
            cnt, hlist = elf.scan_ida_pattern(pat)
            entry: Dict[str, object] = {"hits": cnt, "vas": [f"0x{x:x}" for x in hlist]}
            if hlist:
                entry["first_prev4"] = elf.disasm(max(0, hlist[0] - 16), 4)
                entry["first_disasm"] = elf.disasm(hlist[0], 18)
            og_results[pname] = entry

        # 2) Scan generalized ClientInstance::update anchor candidates
        print("[mc] scanning generalized ClientUpdate anchors...", flush=True)
        update_anchors = scan_client_update_anchors(elf)

        # 2b) Direct vtable discovery for known functions (0x9b6ed98 ClientUpdate, 0x9b7f610 GetLocalPlayer)
        # Works EVEN when C++ RTTI (-fno-rtti) is disabled!
        print("[mc] discovering vtables directly via known methods & BlockSource/Actor probes...", flush=True)
        direct_fn_refs = elf.build_ptr_index({0x9B6ED98, 0x9B7F610})
        direct_ci_vtable: Dict[str, object] = {"refs": {f"0x{k:x}": [f"0x{x:x}" for x in v] for k, v in direct_fn_refs.items()}}
        # For each ref to GetLocalPlayer (0x9b7f610), walk backwards to find vtable base (offset_to_top == 0, rtti_ptr == 0 or zti)!
        for ref_va in direct_fn_refs.get(0x9B7F610, []):
            vt_base = ref_va
            for step in range(1, 200):
                cand = ref_va - step * 8
                val = elf.read_ptr(cand)
                # Under -fno-rtti, vtable prefix is [offset_to_top (<=0, not exec), typeinfo (0)]!
                # Under RTTI, vtable prefix is [offset_to_top (<=0, not exec), typeinfo (non-exec data ptr)]!
                if val is None or not elf.is_exec_va(val):
                    # Note: pure virtual __cxa_pure_virtual IS exec_va, null/zti is NOT exec_va!
                    vt_base = cand + 8
                    break
            slot_of_glp = (ref_va - vt_base) // 8
            prefix_m2 = elf.read_s64(vt_base - 16)
            prefix_m1 = elf.read_ptr(vt_base - 8)
            slots_dump = []
            for si in range(0, 75):
                fp = elf.read_ptr(vt_base + si * 8)
                if fp is None or (fp != 0 and not elf.is_exec_va(fp)):
                    break
                n_d = 22 if (slot_of_glp - 8 <= si <= slot_of_glp + 6) else 6
                slots_dump.append({
                    "slot": si,
                    "vtable_off": f"0x{si * 8:x}",
                    "va": f"0x{fp:x}",
                    "is_update": fp == 0x9B6ED98,
                    "is_getLocalPlayer": fp == 0x9B7F610,
                    "disasm": elf.disasm(fp, n_d) if fp else [],
                })
            direct_ci_vtable[f"vtable_at_0x{vt_base:x}"] = {
                "vt_base": f"0x{vt_base:x}",
                "prefix_offset_to_top": prefix_m2,
                "prefix_typeinfo": f"0x{prefix_m1:x}" if prefix_m1 is not None else None,
                "getLocalPlayer_slot": slot_of_glp,
                "slots": slots_dump,
            }

        # Direct Actor::getPosition() + Actor::getPosPrev() adjacent vtable pair scanner (works even with -fno-rtti!!):
        # Finds EVERY vtable in the binary that has two adjacent slots:
        #   slot[k]  : LDR X0, [X0, #off]; RET
        #   slot[k+1]: LDR Xn, [X0, #off]; ADD X0, Xn, #0xC; RET   (mPosPrev at StateVectorComponent + 0xC!)
        print("[mc] scanning ALL vtables for Actor::getPosition + Actor::getPosPrev pair...", flush=True)
        # Step A: find all tiny functions `LDR X0, [X0, #off]; RET` and `LDR Xn, [X0, #off]; ADD X0, Xn, #0xC; RET` in .text!
        getpos_fns: Dict[int, int] = {}      # fn_va -> off
        getposprev_fns: Dict[int, int] = {}  # fn_va -> off
        ret_bytes = b"\xc0\x03\x5f\xd6"
        for ld in elf.loads:
            if not (ld["flags"] & elf.PF_X):
                continue
            s_off = ld["offset"]
            s_end = s_off + ld["filesz"]
            s_va = ld["vaddr"]
            pos = s_off + 8
            while pos + 4 <= s_end:
                f = elf.mm.find(ret_bytes, pos, s_end)
                if f < 0:
                    break
                if ((f - s_off) & 3) == 0:
                    w_m1 = struct.unpack_from("<I", elf.mm, f - 4)[0]
                    # Check `LDR X0, [X0, #imm]; RET` with 0x100 <= imm <= 0x600
                    if (w_m1 & 0xFFC003FF) == 0xF9400000:
                        imm = ((w_m1 >> 10) & 0xFFF) * 8
                        if 0x100 <= imm <= 0x600:
                            # Ensure clean boundary before w_m1 (previous insn is RET/B/BR/UDF/NOP)
                            w_m2 = struct.unpack_from("<I", elf.mm, f - 8)[0]
                            if (
                                w_m2 == 0xD65F03C0
                                or (w_m2 & 0xFC000000) == 0x14000000
                                or (w_m2 & 0xFFFFFC1F) == 0xD61F0000
                                or w_m2 in (0xD503201F, 0x00000000)
                                or (w_m2 >> 16) == 0xD420
                            ):
                                getpos_fns[s_va + (f - 4 - s_off)] = imm
                    # Check `LDR Xn, [X0, #imm]; ADD X0, Xn, #0xC; RET` (add x0, xn, #0xc -> imm12=0xc -> 0x91003000 | (rn<<5))
                    elif (w_m1 & 0xFFFFFC1F) == 0x91003000 and f >= s_off + 12:
                        rn = (w_m1 >> 5) & 0x1F
                        w_m2 = struct.unpack_from("<I", elf.mm, f - 8)[0]
                        if (w_m2 & 0xFFC003FF) == (0xF9400000 | rn):
                            imm = ((w_m2 >> 10) & 0xFFF) * 8
                            if 0x100 <= imm <= 0x600:
                                getposprev_fns[s_va + (f - 8 - s_off)] = imm
                pos = f + 4

        # Only keep offsets that have BOTH getPosition (off) AND getPosPrev (off, +0xC)!
        shared_offs = set(getpos_fns.values()) & set(getposprev_fns.values())
        cand_pos_vas = {va for va, off in getpos_fns.items() if off in shared_offs}
        cand_prev_vas = {va for va, off in getposprev_fns.items() if off in shared_offs}
        pos_vt_refs = elf.build_ptr_index(cand_pos_vas | cand_prev_vas)
        actor_vtable_matches: List[Dict[str, object]] = []
        prev_slot_set = {sva: fn for fn in cand_prev_vas for sva in pos_vt_refs.get(fn, [])}
        for pfn in cand_pos_vas:
            poff = getpos_fns[pfn]
            for sva in pos_vt_refs.get(pfn, []):
                # Check if sva+8 or sva-8 holds getPosPrev with the SAME field offset!
                for delta in (8, -8, 16):
                    if (sva + delta) in prev_slot_set:
                        prev_fn = prev_slot_set[sva + delta]
                        if getposprev_fns[prev_fn] == poff:
                            # Walk backwards to find vtable base and count how many vtables share this pair (Actor has ~150 subclasses!)
                            vt_b = sva
                            for st in range(1, 120):
                                c = sva - st * 8
                                pv = elf.read_ptr(c)
                                if pv is None or not elf.is_exec_va(pv):
                                    vt_b = c + 8
                                    break
                            actor_vtable_matches.append({
                                "vtable_base": f"0x{vt_b:x}",
                                "getPos_slot": (sva - vt_b) // 8,
                                "getPosPrev_slot": (sva + delta - vt_b) // 8,
                                "getPos_fn": f"0x{pfn:x}",
                                "getPosPrev_fn": f"0x{prev_fn:x}",
                                "state_vector_offset": f"0x{poff:x}",
                            })
        # Summarize by (getPos_fn, getPosPrev_fn, state_vector_offset, getPos_slot)
        actor_sv_summary: Dict[str, Dict[str, object]] = {}
        for m in actor_vtable_matches:
            key = f"{m['state_vector_offset']}@slot{m['getPos_slot']}_{m['getPosPrev_slot']}({m['getPos_fn']},{m['getPosPrev_fn']})"
            if key not in actor_sv_summary:
                actor_sv_summary[key] = {**m, "subclass_vtable_count": 0}
                pfn_i = int(str(m["getPos_fn"]), 16)
                prev_i = int(str(m["getPosPrev_fn"]), 16)
                actor_sv_summary[key]["getPos_disasm"] = elf.disasm(pfn_i, 2)
                actor_sv_summary[key]["getPosPrev_disasm"] = elf.disasm(prev_i, 3)
                # Also check getPosDelta (+0x18) nearby in same vtable!
                vtb_i = int(str(m["vtable_base"]), 16)
                ps = int(m["getPos_slot"])  # type: ignore
                neighbors = []
                for ns in range(max(0, ps - 2), ps + 5):
                    nfp = elf.read_ptr(vtb_i + ns * 8)
                    if nfp and elf.is_exec_va(nfp):
                        neighbors.append({"slot": ns, "va": f"0x{nfp:x}", "disasm": elf.disasm(nfp, 5)})
                actor_sv_summary[key]["neighbor_slots"] = neighbors
            actor_sv_summary[key]["subclass_vtable_count"] = int(actor_sv_summary[key]["subclass_vtable_count"]) + 1  # type: ignore

        # 3) Resolve primary RTTI vtables
        print("[mc] resolving Itanium C++ RTTI vtables...", flush=True)
        rtti_targets = [
            "14ClientInstance",
            "15IClientInstance",
            "11BlockSource",
            "12IBlockSource",
            "5Actor",
            "6Player",
            "11LocalPlayer",
        ]
        rtti = elf.find_rtti_vtables(rtti_targets)

        # 4) Inspect ClientInstance primary vtable slots 0..75 in detail!
        print("[mc] analyzing ClientInstance vtable...", flush=True)
        ci_slots_dump: List[Dict[str, object]] = []
        ci_raw = rtti["14ClientInstance"]["_raw_vtables"]  # type: ignore
        if ci_raw:
            primary_ci = ci_raw[0]
            slots: List[int] = primary_ci["slots"]  # type: ignore
            for idx, fn_va in enumerate(slots[:80]):
                if not fn_va:
                    ci_slots_dump.append({"slot": idx, "va": "0x0"})
                    continue
                # Full disasm around update/getRegion/getLocalPlayer slots (10..55), short elsewhere
                n_ins = 20 if 10 <= idx <= 55 else 6
                item: Dict[str, object] = {
                    "slot": idx,
                    "vtable_off": f"0x{idx * 8:x}",
                    "va": f"0x{fn_va:x}",
                    "disasm": elf.disasm(fn_va, n_ins),
                }
                # Check signature uniqueness for update/getLocalPlayer candidates
                if 12 <= idx <= 50:
                    sig18 = make_arm64_sig(elf, fn_va, 18)
                    c18, _ = elf.scan_ida_pattern(sig18, max_hits=3)
                    item["auto_sig18"] = sig18
                    item["auto_sig18_hits"] = c18
                ci_slots_dump.append(item)

        # 5) Find ALL BlockSource (BlockPos const&) forwarding thunks and match to BlockSource vtable!
        print("[mc] scanning BlockSource (BlockPos const&) forwarding thunks...", flush=True)
        bs_thunks = find_blocksource_blockpos_thunks(elf)
        bs_raw = rtti["11BlockSource"]["_raw_vtables"]  # type: ignore
        bs_slots: List[int] = bs_raw[0]["slots"] if bs_raw else []  # type: ignore
        for th in bs_thunks:
            sidx = int(th["vtable_slot"])  # type: ignore
            # Check exact pattern hits & masked pattern hits
            tva = int(str(th["thunk_va"]), 16)
            ncnt = int(th["insn_count"])  # type: ignore
            exact_hits, _ = elf.scan_ida_pattern(str(th["exact_bytes"]), max_hits=4)
            th["exact_hits"] = exact_hits
            if sidx < len(bs_slots) and bs_slots[sidx]:
                impl_va = bs_slots[sidx]
                th["bs_impl_va"] = f"0x{impl_va:x}"
                th["bs_impl_disasm"] = elf.disasm(impl_va, 28)
                # Follow BL callees inside impl to verify Block::isSolidBlockingBlock / Material check!
                callees: List[Dict[str, object]] = []
                impl_raw = elf.read_bytes(impl_va, 28 * 4)
                if impl_raw:
                    for off in range(0, len(impl_raw), 4):
                        w = struct.unpack_from("<I", impl_raw, off)[0]
                        if (w & 0x7C000000) == 0x14000000:  # B / BL
                            imm26 = w & 0x03FFFFFF
                            if imm26 & (1 << 25):
                                imm26 -= 1 << 26
                            callee_va = impl_va + off + imm26 * 4
                            if elf.is_exec_va(callee_va):
                                callees.append(
                                    {
                                        "at": f"0x{impl_va + off:x}",
                                        "op": "bl" if (w & 0x80000000) else "b",
                                        "callee_va": f"0x{callee_va:x}",
                                        "disasm": elf.disasm(callee_va, 14),
                                    }
                                )
                th["bs_impl_callees"] = callees[:6]

        # Also dump BlockSource vtable slots 48..66 directly around 1.26.52's 0x1b8 (slot 55)
        bs_slots_around_55: List[Dict[str, object]] = []
        for sidx in range(45, min(70, len(bs_slots))):
            fva = bs_slots[sidx]
            bs_slots_around_55.append(
                {
                    "slot": sidx,
                    "vtable_off": f"0x{sidx * 8:x}",
                    "va": f"0x{fva:x}",
                    "disasm": elf.disasm(fva, 14) if fva else [],
                }
            )

        # 6) Inspect Actor, Player, and LocalPlayer vtables for StateVectorComponent offset!
        print("[mc] analyzing Actor / Player / LocalPlayer StateVectorComponent...", flush=True)
        actor_getters: Dict[str, object] = {}
        for cls in ("5Actor", "6Player", "11LocalPlayer"):
            raw_vts = rtti[cls]["_raw_vtables"]  # type: ignore
            if raw_vts:
                actor_getters[cls] = find_actor_state_vector_getters(elf, raw_vts[0]["slots"])  # type: ignore

        actor_slots_12_55: List[Dict[str, object]] = []
        if rtti["5Actor"]["_raw_vtables"]:  # type: ignore
            aslots: List[int] = rtti["5Actor"]["_raw_vtables"][0]["slots"]  # type: ignore
            for sidx in range(12, min(56, len(aslots))):
                fva = aslots[sidx]
                actor_slots_12_55.append(
                    {
                        "slot": sidx,
                        "vtable_off": f"0x{sidx * 8:x}",
                        "va": f"0x{fva:x}",
                        "disasm": elf.disasm(fva, 8) if fva else [],
                    }
                )

        # 7) Deep byte-exact verification of every SPZR 26.60 target!
        print("[mc] running deep verification of ClientInstance, BlockSource & Actor...", flush=True)
        deep: Dict[str, object] = {}

        # 7a) Inspect ClientInstance typeinfo @ 0x13890f40 to see exact RTTI layout, then resolve
        # BlockSource, Actor, Player, LocalPlayer vtables using the EXACT same RTTI layout!
        zti_ci = 0x13890F40
        zti_ptrs = [elf.read_ptr(zti_ci + k * 8) for k in range(8)]
        zti_name_str = ""
        if zti_ptrs[1]:
            nb = elf.read_bytes(zti_ptrs[1], 64)
            if nb:
                zti_name_str = nb.split(b"\x00", 1)[0].decode("utf-8", errors="replace")
        deep["ci_typeinfo_at_0x13890f40"] = {
            "ptrs": [f"0x{x:x}" if x is not None else None for x in zti_ptrs],
            "name_str": zti_name_str,
        }

        # Fix RTTI lookup: scan ALL PT_LOADs (including PT_LOAD[5] rodata at 0x14320000!) for \x00<mangled>\x00
        exact_rtti: Dict[str, object] = {}
        target_names = ["14ClientInstance", "11BlockSource", "5Actor", "3Mob", "6Player", "11LocalPlayer"]
        all_name_vas: Dict[str, List[int]] = {t: [] for t in target_names}
        name_va_set: set[int] = set()
        for ld in elf.loads:
            if ld["flags"] & elf.PF_W:
                continue
            s_off, s_end, s_va = ld["offset"], ld["offset"] + ld["filesz"], ld["vaddr"]
            for t in target_names:
                ndl = b"\x00" + t.encode("ascii") + b"\x00"
                p = s_off
                while p < s_end:
                    f = elf.mm.find(ndl, p, s_end)
                    if f < 0:
                        break
                    va = s_va + (f + 1 - s_off)
                    all_name_vas[t].append(va)
                    name_va_set.add(va)
                    p = f + 1
        # Map name_va -> zti_va (check both exact and high-bit-set 0x8000000000000000!)
        nrefs = elf.build_ptr_index(name_va_set)
        all_ztis: Dict[str, List[int]] = {t: [] for t in target_names}
        zti_set: set[int] = set()
        for t in target_names:
            for nva in all_name_vas[t]:
                for rva in nrefs.get(nva, []):
                    all_ztis[t].append(rva - 8)
                    zti_set.add(rva - 8)
        zrefs = elf.build_ptr_index(zti_set)
        primary_vtables: Dict[str, int] = {}
        for t in target_names:
            vts = []
            for zva in all_ztis[t]:
                for rva in zrefs.get(zva, []):
                    ot = elf.read_s64(rva - 8)
                    vbase = rva + 8
                    f0 = elf.read_ptr(vbase)
                    f1 = elf.read_ptr(vbase + 8)
                    if ot is not None and -0x10000 <= ot <= 0 and (
                        (f0 and elf.is_exec_va(f0)) or (f1 and elf.is_exec_va(f1))
                    ):
                        cnt = 0
                        for si in range(400):
                            fp = elf.read_ptr(vbase + si * 8)
                            if fp is None or (fp != 0 and not elf.is_exec_va(fp)):
                                break
                            if fp == 0:
                                nx = elf.read_ptr(vbase + (si + 1) * 8)
                                if nx is not None and nx != 0 and not elf.is_exec_va(nx):
                                    break
                            cnt += 1
                        vts.append({"vtable_va": f"0x{vbase:x}", "offset_to_top": ot, "slot_count": cnt, "_va": vbase})
            vts.sort(key=lambda x: (x["offset_to_top"] != 0, -int(x["slot_count"])))  # type: ignore
            if vts and vts[0]["offset_to_top"] == 0:
                primary_vtables[t] = int(vts[0]["_va"])  # type: ignore
            exact_rtti[t] = {
                "zts": [f"0x{x:x}" for x in all_name_vas[t]],
                "zti": [f"0x{x:x}" for x in all_ztis[t]],
                "vtables": [{k: v for k, v in vt.items() if k != "_va"} for vt in vts[:8]],
            }
        deep["exact_rtti"] = exact_rtti

        # 7b) Full disassembly of ClientInstance::update (0x9b6ed98) + 8 insns before it,
        # plus check BL/vtable xrefs to 0x9b6ed98 and scan ClientInstance vtable (all slots) for update/getRegion/getLocalPlayer!
        deep["client_update_prev8"] = elf.disasm(0x9B6ED98 - 32, 8)
        deep["client_update_body"] = elf.disasm(0x9B6ED98, 45)
        # Disassemble full bodies of ClientInstance slot 29, 30, 31, 32, 33, 38, 39, 41, 42, 43
        ci_vt = primary_vtables.get("14ClientInstance", 0x1388FE70)
        ci_detail: Dict[str, object] = {}
        for si in (27, 28, 29, 30, 31, 32, 33, 34, 38, 39, 40, 41, 42, 43):
            fp = elf.read_ptr(ci_vt + si * 8)
            if fp and elf.is_exec_va(fp):
                ci_detail[f"slot_{si}_0x{si*8:x}_at_0x{fp:x}"] = elf.disasm(fp, 38)
        # Also search ALL slots (0..350) of ClientInstance primary vtable for:
        #   - 0x9b6ed98 (ClientInstance::update)
        #   - any function touching [x0, #0x240] (mLocalPlayer) or calling slot 30/31 (#0xf0/#0xf8)
        ci_all_interesting = []
        for si in range(350):
            fp = elf.read_ptr(ci_vt + si * 8)
            if fp is None or (fp != 0 and not elf.is_exec_va(fp)):
                break
            if not fp:
                continue
            raw = elf.read_bytes(fp, 24 * 4) or b""
            ws = struct.unpack_from(f"<{len(raw)//4}I", raw, 0)
            tags = []
            if fp == 0x9B6ED98:
                tags.append("EXACT_UPDATE")
            for w in ws:
                # ADD Xd, Xn, #0x240 -> imm12 = 0x240 -> (w >> 10) & 0xfff == 0x240, op 0x91
                if (w & 0xFFC00000) == 0x91000000 and ((w >> 10) & 0xFFF) == 0x240:
                    tags.append("add_0x240_mLocalPlayer")
                # LDR Xd, [Xn, #0xf0 or #0xf8]
                if (w & 0xFFC00000) == 0xF9400000 and ((w >> 10) & 0xFFF) * 8 in (0xF0, 0xF8):
                    tags.append(f"calls_vt_0x{((w >> 10) & 0xFFF) * 8:x}")
                # Check direct B or BL to 0x9b6ed98
            if tags or (0x9B6E000 <= fp <= 0x9B70000):
                ci_all_interesting.append({
                    "slot": si,
                    "vtable_off": f"0x{si*8:x}",
                    "va": f"0x{fp:x}",
                    "tags": sorted(set(tags)),
                    "disasm": elf.disasm(fp, 28),
                })
        # Also scan ALL sub-vtables of ClientInstance for 0x9b6ed98!
        update_in_ci = []
        for si in range(-20, 450):
            fp = elf.read_ptr(ci_vt + si * 8)
            if fp == 0x9B6ED98:
                update_in_ci.append({"rel_slot": si, "addr": f"0x{ci_vt + si*8:x}"})
        # Check direct BL/B callers to 0x9b6ed98 in ClientInstance region (0x9b50000..0x9bc0000)
        update_callers = []
        target_va = 0x9B6ED98
        c_start, c_end = 0x9B00000, 0x9C50000
        raw_c = elf.read_bytes(c_start, c_end - c_start)
        if raw_c:
            for off in range(0, len(raw_c), 4):
                w = struct.unpack_from("<I", raw_c, off)[0]
                if (w & 0x7C000000) == 0x14000000:
                    imm26 = w & 0x03FFFFFF
                    if imm26 & (1 << 25):
                        imm26 -= 1 << 26
                    cur_va = c_start + off
                    if cur_va + imm26 * 4 == target_va:
                        update_callers.append({
                            "at": f"0x{cur_va:x}",
                            "op": "bl" if (w & 0x80000000) else "b",
                            "context": elf.disasm(max(0, cur_va - 24), 14),
                        })
        # Also check ClientInstance::update's own vtable calls (#0x568 = slot 173, #0x4e8 = slot 157) on ClientInstance primary vtable!
        for check_slot in (157, 173):
            fp = elf.read_ptr(ci_vt + check_slot * 8)
            if fp and elf.is_exec_va(fp):
                ci_detail[f"update_callee_slot_{check_slot}_0x{check_slot*8:x}_at_0x{fp:x}"] = elf.disasm(fp, 12)
        deep["ci_slots_detail"] = ci_detail
        deep["ci_interesting_slots"] = ci_all_interesting[:25]
        deep["update_in_ci_vtables"] = update_in_ci
        deep["update_callers"] = update_callers[:10]

        # 7c) BlockSource primary vtable & slot 55 (0x1b8) full disassembly + callees!
        bs_vt = primary_vtables.get("11BlockSource", 0)
        bs_detail: Dict[str, object] = {"vtable_va": f"0x{bs_vt:x}"}
        if bs_vt:
            for si in range(50, 62):
                fp = elf.read_ptr(bs_vt + si * 8)
                if fp and elf.is_exec_va(fp):
                    entry = {"va": f"0x{fp:x}", "disasm": elf.disasm(fp, 24)}
                    if si == 55:
                        # Follow all BL/B targets inside slot 55!
                        callees = []
                        rb = elf.read_bytes(fp, 24 * 4) or b""
                        for off in range(0, len(rb), 4):
                            w = struct.unpack_from("<I", rb, off)[0]
                            if (w & 0x7C000000) == 0x14000000:
                                imm26 = w & 0x03FFFFFF
                                if imm26 & (1 << 25):
                                    imm26 -= 1 << 26
                                cva = fp + off + imm26 * 4
                                if elf.is_exec_va(cva):
                                    callees.append({"at": f"0x{fp+off:x}", "callee": f"0x{cva:x}", "disasm": elf.disasm(cva, 18)})
                        entry["callees"] = callees
                    bs_detail[f"slot_{si}_0x{si*8:x}"] = entry
        deep["blocksource_detail"] = bs_detail

        # 7d) Actor, Player, LocalPlayer primary vtable full scan for getPosition(), getPosPrev(),
        # getStateVectorComponent(), and ALL short field/component reads!
        actor_detail: Dict[str, object] = {}
        for cls in ("5Actor", "6Player", "11LocalPlayer"):
            avt = primary_vtables.get(cls, 0)
            if not avt:
                continue
            slots_list: List[int] = []
            for si in range(280):
                fp = elf.read_ptr(avt + si * 8)
                if fp is None or (fp != 0 and not elf.is_exec_va(fp)):
                    break
                slots_list.append(fp)
            # Dump EVERY short leaf method (<= 6 insns before RET/B) in the entire vtable!
            leaves = []
            for si, fp in enumerate(slots_list):
                if not fp:
                    continue
                rb = elf.read_bytes(fp, 28)
                if not rb:
                    continue
                ws = struct.unpack_from("<7I", rb, 0)
                ret_at = None
                for k in range(7):
                    if ws[k] == 0xD65F03C0 or (ws[k] & 0xFC000000) == 0x14000000:
                        ret_at = k
                        break
                    if (ws[k] & 0xFC000000) == 0x94000000:  # BL -> not leaf
                        break
                if ret_at is not None and 1 <= ret_at <= 6:
                    # Check if first insn loads from [x0, #imm]
                    w0 = ws[0]
                    if (w0 & 0xFFC003E0) == 0xF9400000:  # LDR Xd, [X0, #imm]
                        imm = ((w0 >> 10) & 0xFFF) * 8
                        leaves.append({
                            "slot": si,
                            "vtable_off": f"0x{si*8:x}",
                            "va": f"0x{fp:x}",
                            "x0_ldr_off": f"0x{imm:x}",
                            "disasm": elf.disasm(fp, ret_at + 1),
                        })
            actor_detail[cls] = {
                "vtable_va": f"0x{avt:x}",
                "slot_count": len(slots_list),
                "x0_ptr_leaf_methods": leaves,
            }
        # Also disassemble Actor::tryGetFromEntity (0xaf67fb0) and check Actor methods near it for mStateVectorComponent!
        deep["actor_detail"] = actor_detail
        # Also check all functions in Actor TU reading [x0, #0x1d0..0x260] followed by RET (without strict prev-insn filter)!
        sv_pairs = []
        if primary_vtables.get("11LocalPlayer") or primary_vtables.get("5Actor"):
            avt = primary_vtables.get("11LocalPlayer") or primary_vtables["5Actor"]
            for si in range(280):
                fp = elf.read_ptr(avt + si * 8)
                if not fp or not elf.is_exec_va(fp):
                    break
                if si < 45:
                    sv_pairs.append({"slot": si, "off": f"0x{si*8:x}", "va": f"0x{fp:x}", "d": elf.disasm(fp, 6)})
        deep["localplayer_first_45_slots"] = sv_pairs

        # 7e) RTTI-independent BlockSource vtable finder: find every vtable whose functions live in
        # the BlockSource TU around 0x1037352c (0x10360000..0x10390000)!
        bs_vt_cands: Dict[int, int] = {}
        for sva, tva in elf.rela_relative.items():
            if 0x10368000 <= tva <= 0x10385000:
                # Walk back to vtable start
                vb = sva
                for st in range(1, 150):
                    pv = elf.read_ptr(sva - st * 8)
                    if pv is None or not elf.is_exec_va(pv):
                        vb = sva - (st - 1) * 8
                        break
                bs_vt_cands[vb] = bs_vt_cands.get(vb, 0) + 1
        top_bs_vts = sorted(bs_vt_cands.items(), key=lambda kv: -kv[1])[:4]
        bs_direct = []
        for vb, hits_n in top_bs_vts:
            fp55 = elf.read_ptr(vb + 0x1B8)
            zti_b = elf.read_ptr(vb - 8)
            item: Dict[str, object] = {
                "vtable_va": f"0x{vb:x}",
                "tu_slot_hits": hits_n,
                "zti": f"0x{zti_b:x}" if zti_b else None,
                "slot55_0x1b8_va": f"0x{fp55:x}" if fp55 else None,
                "slot55_disasm": elf.disasm(fp55, 26) if (fp55 and elf.is_exec_va(fp55)) else [],
            }
            if fp55 and elf.is_exec_va(fp55):
                rb = elf.read_bytes(fp55, 26 * 4) or b""
                cals = []
                for off in range(0, len(rb), 4):
                    w = struct.unpack_from("<I", rb, off)[0]
                    if (w & 0x7C000000) == 0x14000000:
                        imm26 = w & 0x03FFFFFF
                        if imm26 & (1 << 25):
                            imm26 -= 1 << 26
                        cva = fp55 + off + imm26 * 4
                        if elf.is_exec_va(cva):
                            cals.append({"callee": f"0x{cva:x}", "disasm": elf.disasm(cva, 16)})
                item["slot55_callees"] = cals
            bs_direct.append(item)
        deep["blocksource_direct_vtables"] = bs_direct

        # 7f) RTTI-independent LocalPlayer StateVectorComponent::mPos reader scan!
        # Find call sites in ClientInstance/Sound area (0x9000000..0xc000000) that call
        # client->vtable[31] (ldr xN, [xM, #0xf8]; blr xN -> imm12 = 0x1f -> 0xF9407C00)
        # followed within 10 insns by reading [x0, #off] and loading float/vec3 (s/d regs or +0xc)!
        lp_field_hist: Dict[str, int] = {}
        lp_pos_samples: List[Dict[str, object]] = []
        scan_s, scan_e = 0x9500000, 0xB800000
        sraw = elf.read_bytes(scan_s, scan_e - scan_s) or b""
        # Fast search for byte sequence `40 f9` where word is `ldr xN, [xM, #0xf8]` ((w & 0xFFFFFC00) == 0xF9407C00)
        for off in range(0, len(sraw) - 64, 4):
            w = struct.unpack_from("<I", sraw, off)[0]
            if (w & 0xFFFFFC00) != 0xF9407C00:
                continue
            rn_fn = w & 0x1F
            w_blr = struct.unpack_from("<I", sraw, off + 4)[0]
            w_blr2 = struct.unpack_from("<I", sraw, off + 8)[0]
            call_off = None
            if w_blr == (0xD63F0000 | (rn_fn << 5)):
                call_off = off + 4
            elif w_blr2 == (0xD63F0000 | (rn_fn << 5)):
                call_off = off + 8
            if call_off is None:
                continue
            # Inspect next 10 instructions after BLR (returning LocalPlayer* in X0)
            after = struct.unpack_from("<10I", sraw, call_off + 4)
            # Usually CBZ X0, ... first
            if (after[0] & 0xFF00001F) != 0xB4000000:
                continue
            for k in range(1, 8):
                wk = after[k]
                # LDR Xd, [X0, #uimm12*8]
                if (wk & 0xFFC003E0) == 0xF9400000:
                    rd = wk & 0x1F
                    f_off = ((wk >> 10) & 0xFFF) * 8
                    if 0x80 <= f_off <= 0x600:
                        fkey = f"0x{f_off:x}"
                        lp_field_hist[fkey] = lp_field_hist.get(fkey, 0) + 1
                        # Check if subsequent insns read float/double/vec3 from [Xrd, #0/#4/#8/#0xc]!
                        vec_read = False
                        for j in range(k + 1, min(k + 6, 10)):
                            wj = after[j]
                            jrn = (wj >> 5) & 0x1F
                            if jrn != rd:
                                continue
                            top = wj >> 24
                            # BD=ldr s, FD=ldr d, 2D=ldp s, 6D=ldp d, 3D=ldr q, B9=ldr w, 29=ldp w
                            if top in (0xBD, 0xFD, 0x2D, 0x6D, 0x3D):
                                vec_read = True
                                break
                        if vec_read and len(lp_pos_samples) < 20:
                            cva = scan_s + off
                            lp_pos_samples.append({
                                "at": f"0x{cva:x}",
                                "player_field_offset": fkey,
                                "disasm": elf.disasm(cva, 14),
                            })
                    break
        deep["localplayer_field_histogram"] = dict(
            sorted(lp_field_hist.items(), key=lambda kv: -kv[1])[:25]
        )
        deep["localplayer_vec3_read_samples"] = lp_pos_samples
        # Also disassemble Actor::getPosition via any vtable calls on LocalPlayer (`ldr x8, [x0]; ldr x8, [x8, #voff]; blr x8`)!
        lp_vcall_hist: Dict[str, int] = {}
        for off in range(0, len(sraw) - 64, 4):
            w = struct.unpack_from("<I", sraw, off)[0]
            if (w & 0xFFFFFC00) != 0xF9407C00:
                continue
            rn_fn = w & 0x1F
            w1 = struct.unpack_from("<I", sraw, off + 4)[0]
            if w1 != (0xD63F0000 | (rn_fn << 5)):
                continue
            after = struct.unpack_from("<6I", sraw, off + 8)
            if (after[0] & 0xFF00001F) == 0xB4000000 and (after[1] & 0xFFFFFFE0) == 0xF9400000:
                vr = after[1] & 0x1F
                if (after[2] & 0xFFC003E0) == (0xF9400000 | (vr << 5)):
                    voff = ((after[2] >> 10) & 0xFFF) * 8
                    kstr = f"slot_{voff//8}_0x{voff:x}"
                    lp_vcall_hist[kstr] = lp_vcall_hist.get(kstr, 0) + 1
        deep["localplayer_vcall_histogram"] = dict(
            sorted(lp_vcall_hist.items(), key=lambda kv: -kv[1])[:20]
        )

        # Clean internal _raw_vtables before JSON serialization
        rtti_clean = {
            k: {kk: vv for kk, vv in v.items() if kk != "_raw_vtables"} for k, v in rtti.items()
        }

        return {
            "build_id": elf.build_id(),
            "comment": elf.comment(),
            "soname": soname,
            "needed": needed,
            "rela_relative_count": len(elf.rela_relative),
            "relr_count": elf.relr_count,
            "loads": [
                {
                    "vaddr": f"0x{l['vaddr']:x}",
                    "offset": f"0x{l['offset']:x}",
                    "filesz": f"0x{l['filesz']:x}",
                    "memsz": f"0x{l['memsz']:x}",
                    "flags": l["flags"],
                    "align": f"0x{l['align']:x}",
                }
                for l in elf.loads
            ],
            "version_strings": sorted(ver_hits)[:30],
            "fmod_import_count": len(fmod_imports),
            "fmod_imports": fmod_imports,
            "og_2652_pattern_results": og_results,
            "generalized_client_update_anchors": update_anchors,
            "direct_client_instance_vtables": direct_ci_vtable,
            "direct_actor_state_vector_summary": actor_sv_summary,
            "rtti": rtti_clean,
            "client_instance_vtable_slots": ci_slots_dump,
            "blocksource_blockpos_thunks": bs_thunks,
            "blocksource_vtable_slots_45_70": bs_slots_around_55,
            "actor_state_vector_getters": actor_getters,
            "actor_vtable_slots_12_55": actor_slots_12_55,
            "deep": deep,
        }
    finally:
        elf.close()


def main() -> int:
    p = argparse.ArgumentParser()
    p.add_argument("--fmod-url", default="")
    p.add_argument("--mc-url", default="")
    p.add_argument("--fmod-path", type=Path, default=None)
    p.add_argument("--mc-path", type=Path, default=None)
    p.add_argument("--workdir", type=Path, required=True)
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--summary", type=Path, required=True)
    args = p.parse_args()

    args.workdir.mkdir(parents=True, exist_ok=True)
    report: Dict[str, object] = {"downloads": {}}

    fmod_path = args.fmod_path
    if not fmod_path and args.fmod_url:
        fmod_path = args.workdir / "libfmod.so"
        report["downloads"]["libfmod.so"] = download_mediafire(args.fmod_url, fmod_path)  # type: ignore

    mc_path = args.mc_path
    if not mc_path and args.mc_url:
        mc_path = args.workdir / "libminecraftpe.so"
        report["downloads"]["libminecraftpe.so"] = download_mediafire(args.mc_url, mc_path)  # type: ignore

    if fmod_path and fmod_path.is_file():
        print("[fmod] auditing libfmod.so...", flush=True)
        report["libfmod"] = audit_libfmod(fmod_path)

    if mc_path and mc_path.is_file():
        print("[mc] auditing libminecraftpe.so...", flush=True)
        report["libminecraftpe"] = audit_libminecraftpe(mc_path)

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    # Write concise human-readable summary too
    lines: List[str] = ["# Bedrock 26.60 AArch64 RE Summary\n"]
    if "downloads" in report:
        lines.append("## Downloads")
        for k, v in report["downloads"].items():  # type: ignore
            lines.append(f"- `{k}`: `{v['size']}` B, sha256 `{v['sha256']}`")
    if "libfmod" in report:
        fm = report["libfmod"]  # type: ignore
        lines.append("\n## libfmod.so")
        lines.append(f"- Build ID: `{fm['build_id']}`")
        lines.append(f"- Versions: `{fm['version_strings']}`")
        lines.append(f"- PT_LOAD: `{fm['loads']}`")
        missing = [k for k, v in fm["symbols"].items() if not v["present"]]
        present = [k for k, v in fm["symbols"].items() if v["present"]]
        lines.append(f"- Present SPZR symbols ({len(present)}/{len(fm['symbols'])}): missing={missing}")
    if "libminecraftpe" in report:
        mc = report["libminecraftpe"]  # type: ignore
        lines.append("\n## libminecraftpe.so")
        lines.append(f"- Build ID: `{mc['build_id']}`")
        lines.append(f"- Comment: `{mc['comment']}`")
        lines.append(f"- Version strings: `{mc['version_strings']}`")
        lines.append(f"- PT_LOAD: `{mc['loads']}`")
        lines.append(f"- FMOD imports: {mc['fmod_import_count']}")
        lines.append("\n### 1.26.52 Pattern Results on 26.60")
        for k, v in mc["og_2652_pattern_results"].items():
            lines.append(f"- `{k}`: hits={v['hits']} vas={v['vas']}")
        lines.append("\n### RTTI Vtables")
        for k, v in mc["rtti"].items():
            lines.append(f"- `{k}`: zts={v['zts']} zti={v['zti']} vtables={v['vtables']}")
        lines.append("\n### Direct ClientInstance Vtables")
        for k, v in mc.get("direct_client_instance_vtables", {}).items():
            if k == "refs":
                lines.append(f"- refs: `{v}`")
            else:
                lines.append(
                    f"- `{k}`: offset_to_top={v['prefix_offset_to_top']} "
                    f"typeinfo={v['prefix_typeinfo']} getLocalPlayer_slot={v['getLocalPlayer_slot']} "
                    f"slots_dumped={len(v['slots'])}"
                )
        lines.append("\n### Direct Actor StateVector Summary (getPos + getPosPrev pairs)")
        for k, v in sorted(
            mc.get("direct_actor_state_vector_summary", {}).items(),
            key=lambda kv: -kv[1]["subclass_vtable_count"],
        )[:15]:
            lines.append(
                f"- `{k}`: subclass_vtables={v['subclass_vtable_count']} "
                f"offset=`{v['state_vector_offset']}` slot={v['getPos_slot']}/{v['getPosPrev_slot']}"
            )
        for k, v in mc["actor_state_vector_getters"].items():
            lines.append(f"- `{k}`: {len(v)} getters")
            for g in v:
                lines.append(
                    f"  - slot {g['slot']} ({g['vtable_off']}) @ {g['fn_va']}: "
                    f"{g['kind']} field={g['field_offset']}"
                )
        lines.append("\n### BlockSource (BlockPos const&) Thunks")
        for th in mc["blocksource_blockpos_thunks"]:
            lines.append(
                f"- thunk {th['thunk_va']} -> slot {th['vtable_slot']} ({th['vtable_offset']}) "
                f"impl={th.get('bs_impl_va', '?')} exact_hits={th.get('exact_hits', '?')} "
                f"bytes=`{th['exact_bytes']}`"
            )
        lines.append("\n### Generalized ClientUpdate Anchors")
        for a in mc["generalized_client_update_anchors"][:10]:
            lines.append(
                f"- entry {a['entry_va']} (anchor {a['anchor_va']}, {a['tpidr_reg']}, "
                f"pairs={a['store_pairs']}, tail={a['tail_b3']}, score={a['tail_score']})"
            )

    args.summary.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print("\n".join(lines), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

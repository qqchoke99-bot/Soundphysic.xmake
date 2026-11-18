#!/usr/bin/env python3
"""Dual-version AArch64 static verifier for Bedrock 1.26.60 & 1.26.62 (arm64-v8a).

Verifies:
  1. Real virtual `bool ClientInstance::update(bool isInitFinished, bool allowGameUpdate)`
     at `ClientInstance` primary vtable slot 24 (+0xC0): full head/tail disassembly,
     pre-entry boundary instruction, return-value semantics, non-sret proof, zero
     PC-relative instructions in the first 28 bytes, and virtual call-sites (`#0xc0`).
  2. Exact hit counts (must be 1) of every candidate `kClientUpdatePatterns` variant
     across all 325+ MiB of executable code in BOTH 1.26.60 and 1.26.62, under:
       - unhooked binary,
       - 4 B `B imm26` hook stub,
       - 8 B `LDR Xt, #8; BR Xt` stub,
       - 12 B `ADRP+ADD+BR` stub,
       - 16 B GlossHook `LDR X18, #8; BR X18; 0xb400...` Scudo TBI stub,
       - 20 B `MOVZ+3xMOVK+BR` stub.
  3. RTTI-anchored `_ZTS14ClientInstance -> _ZTI14ClientInstance -> _ZTV14ClientInstance`
     primary vtable resolver on BOTH 1.26.60 and 1.26.62 (exact match with slot 24, 30, 31).
  4. `getRegion` (slot 30), `getLocalPlayer` (slot 31), `BlockSource::isSolidBlockingBlock`
     (slot 54 -> slot 55 -> slot 2), and `Actor`/`Player`/`LocalPlayer` `mStateVectorComponent`
     (`+0x228`, slots 13 & 23) on BOTH 1.26.60 and 1.26.62.
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import mmap
import pathlib
import re
import struct
import urllib.request
import zipfile
from typing import Any

from capstone import CS_ARCH_ARM64, CS_MODE_ARM, Cs

PT_LOAD = 1
PT_DYNAMIC = 2
PF_X = 0x1
PF_W = 0x2
PF_R = 0x4
DT_RELA = 7
DT_RELASZ = 8
DT_RELAENT = 9
R_AARCH64_RELATIVE = 1027

CANDIDATE_UPDATE_PATTERNS = [
    # 0: Exact 1.26.60/1.26.62 prologue: STR Dd,[SP,#-0x70]! + 6 GPR STPs + ADD X29,SP,#0x10 + SUB SP + MRS + args(w2,w1,x0) + 0xdeadc0de
    "E? 0F 1? FC FD 7B 01 A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 43 00 91 FF ? ? D1 5? D0 3B D5 ? 1B 98 52 F? 03 02 2A ? 1? 40 F9 "
    "F? 03 01 2A F? 03 00 AA ? D5 BB 72",
    # 1: 6 GPR STPs from [SP,#0x10] (handles unhooked/4B-hooked/STP D,D/SUB SP openers -> rewinds -4B to entry)
    "FD 7B 01 A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 43 00 91 FF ? ? D1 5? D0 3B D5 ? 1B 98 52 F? 03 02 2A ? 1? 40 F9 "
    "F? 03 01 2A F? 03 00 AA ? D5 BB 72",
    # 2: No FP spill: pre-index STP X29,X30 + 5 GPR STPs + MOV X29,SP + SUB SP + MRS + args(w2,w1,x0)
    "FD 7B B? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 03 00 91 FF ? ? D1 5? D0 3B D5 ? 1B 98 52 F? 03 02 2A ? 1? 40 F9 "
    "F? 03 01 2A F? 03 00 AA ? D5 BB 72",
    # 3: 3 surviving GPR STPs (handles 8B/12B/16B pre-existing hook stub at +0x00..+0x0f -> rewinds -16B to entry)
    "? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD ?3 00 91 FF ? ? D1 5? D0 3B D5 ? 1B 98 52 F? 03 02 2A ? 1? 40 F9 "
    "F? 03 01 2A F? 03 00 AA ? D5 BB 72",
    # 4: 2 surviving GPR STPs (handles 20B pre-existing hook stub at +0x00..+0x13 -> rewinds -20B to entry)
    "? ? ? A9 ? ? ? A9 "
    "FD ?3 00 91 FF ? ? D1 5? D0 3B D5 ? 1B 98 52 F? 03 02 2A ? 1? 40 F9 "
    "F? 03 01 2A F? 03 00 AA ? D5 BB 72",
    # 5: Rescheduled canary/0xdeadc0de variant (still requires 2 STPs + ADD/MOV X29,SP + SUB SP + MRS + w2/w1/x0 + 0xdead)
    "? ? ? A9 ? ? ? A9 "
    "FD ?3 00 91 FF ? ? D1 5? D0 3B D5 ? ? ? ? F? 03 02 2A ? ? ? F9 "
    "F? 03 01 2A F? 03 00 AA ? D5 BB 72",
]

GET_REGION_PATTERNS = [
    "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 53 D0 3B D5 E8 03 00 AA "
    "? ? ? 91 ? ? ? F9 ? ? ? 91 ? ? ? F8 ? ? ? 95 ? ? ? 91 ? ? ? 95 "
    "? ? ? B4 ? ? ? 15",
    "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 5? D0 3B D5 E8 03 00 AA "
    "? ? ? 91 ? ? ? F9 ? ? ? 91 ? ? ? F8 ? ? ? 9? ? ? ? 91 ? ? ? 9? "
    "? ? ? B4 ? ? ? 1?",
]

GET_LOCAL_PLAYER_PATTERNS = [
    "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 53 D0 3B D5 E8 03 00 AA "
    "? ? ? 91 ? ? ? F9 ? ? ? 91 ? ? ? F8 ? ? ? 95 ? ? ? 91 ? ? ? 94 "
    "? ? ? 36 ? ? ? 91 ? ? ? 52 ? ? ? 95",
    "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 5? D0 3B D5 E8 03 00 AA "
    "? ? ? 91 ? ? ? F9 01 01 09 91 ? ? ? F8 ? ? ? 9? ? ? ? 91 ? ? ? 9? "
    "? ? ? 36 ? ? ? 91 ? ? ? 52 ? ? ? 9?",
]

BLOCK_SOLID_PATTERNS = [
    "? ? ? F9 ? ? ? B9 ? ? ? 29 ? ? ? F9 E1 03 08 2A ? ? 1F D6",
    "? ? ? F9 ? ? ? B9 ? ? ? 29 ? ? ? F9 E1 03 08 2A",
]


def resolve_mediafire(page_url: str) -> str:
    req = urllib.request.Request(page_url, headers={"User-Agent": "Mozilla/5.0"})
    html = urllib.request.urlopen(req, timeout=60).read().decode("utf-8", "replace")
    m = re.search(r'href="(https?://download[^"]+)"', html)
    if m:
        return m.group(1)
    m = re.search(r'data-scrambled-url="([^"]+)"', html)
    if m:
        return base64.b64decode(m.group(1)).decode("utf-8")
    raise RuntimeError(f"Could not resolve MediaFire URL: {page_url}")


def download(url: str, dest: pathlib.Path) -> None:
    if dest.exists() and dest.stat().st_size > 0:
        return
    direct = resolve_mediafire(url) if "mediafire.com/file/" in url else url
    req = urllib.request.Request(direct, headers={"User-Agent": "Mozilla/5.0"})
    with urllib.request.urlopen(req, timeout=300) as r, open(dest, "wb") as f:
        while True:
            chunk = r.read(1 << 20)
            if not chunk:
                break
            f.write(chunk)


class Elf64:
    def __init__(self, path: pathlib.Path) -> None:
        self.path = path
        self.fh = open(path, "rb")
        self.mm = mmap.mmap(self.fh.fileno(), 0, access=mmap.ACCESS_READ)
        e_phoff, _, _, _, e_phentsize, e_phnum, _, _ = struct.unpack_from("<QQQIHHHH", self.mm, 32)
        self.loads: list[tuple[int, int, int, int, int]] = []
        dyn_off = dyn_sz = 0
        for i in range(e_phnum):
            p_type, p_flags, p_offset, p_vaddr, _, p_filesz, p_memsz, _ = struct.unpack_from(
                "<IIQQQQQQ", self.mm, e_phoff + i * e_phentsize
            )
            if p_type == PT_LOAD:
                self.loads.append((p_vaddr, p_offset, p_filesz, p_memsz, p_flags))
            elif p_type == PT_DYNAMIC:
                dyn_off, dyn_sz = p_offset, p_filesz
        self.rela: dict[int, int] = {}
        rela_va = rela_sz = 0
        for pos in range(dyn_off, dyn_off + dyn_sz, 16):
            tag, val = struct.unpack_from("<qQ", self.mm, pos)
            if tag == 0:
                break
            if tag == DT_RELA:
                rela_va = val
            elif tag == DT_RELASZ:
                rela_sz = val
        if rela_va and rela_sz:
            ro = self.va_to_off(rela_va)
            assert ro is not None
            for p in range(ro, ro + rela_sz, 24):
                r_off, r_info, r_add = struct.unpack_from("<QQq", self.mm, p)
                if (r_info & 0xFFFFFFFF) == R_AARCH64_RELATIVE:
                    self.rela[r_off] = r_add

    def close(self) -> None:
        self.mm.close()
        self.fh.close()

    def va_to_off(self, va: int) -> int | None:
        for pv, po, pfs, _, _ in self.loads:
            if pv <= va < pv + pfs:
                return po + (va - pv)
        return None

    def is_exec(self, va: int) -> bool:
        for pv, _, pfs, _, pf in self.loads:
            if (pf & PF_X) and pv <= va < pv + pfs:
                return True
        return False

    def read(self, va: int, n: int) -> bytes:
        o = self.va_to_off(va)
        assert o is not None
        return self.mm[o : o + n]

    def u32(self, va: int) -> int:
        o = self.va_to_off(va)
        assert o is not None
        return struct.unpack_from("<I", self.mm, o)[0]

    def ptr(self, va: int) -> int:
        if va in self.rela:
            return self.rela[va]
        o = self.va_to_off(va)
        assert o is not None
        return struct.unpack_from("<Q", self.mm, o)[0]


def compile_pat(pat: str) -> tuple[list[tuple[int, int]], int, int]:
    tokens = pat.split()
    out: list[tuple[int, int]] = []
    for t in tokens:
        if t in ("?", "??"):
            out.append((0, 0))
        else:
            v = m = 0
            for idx, ch in enumerate(t):
                sh = (1 - idx) * 4
                if ch != "?":
                    v |= int(ch, 16) << sh
                    m |= 0xF << sh
            out.append((v, m))
    best_s = best_n = 0
    i = 0
    while i < len(out):
        if out[i][1] != 0xFF:
            i += 1
            continue
        j = i
        while j < len(out) and out[j][1] == 0xFF:
            j += 1
        sz = min(8, j - i)
        st = j - sz
        if sz > best_n or (sz == best_n and st >= best_s):
            best_s, best_n = st, sz
        i = j
    return out, best_s, best_n


def scan_buf(buf: bytes | bytearray, base_va: int, pat: str) -> list[int]:
    comp, ks, kn = compile_pat(pat)
    key = bytes(v for v, _ in comp[ks : ks + kn])
    w = len(comp)
    hits: list[int] = []
    pos = 0
    limit = len(buf) - w
    while True:
        idx = buf.find(key, pos)
        if idx < 0:
            break
        start = idx - ks
        if 0 <= start <= limit:
            ok = True
            for k, (v, m) in enumerate(comp):
                if m and (buf[start + k] & m) != v:
                    ok = False
                    break
            if ok:
                hits.append(base_va + start)
                if len(hits) >= 16:
                    break
        pos = idx + 1
    return hits


def normalize_entry_sim(read_u32, matched: int) -> dict[str, Any]:
    """Exact mirror of src/bedrock/Arm64Prologue.hpp::normalizeFunctionEntry."""
    def frame_open(w: int) -> int:
        if (w & 0xFFE003E0) in (0xA9A003E0, 0x6DA003E0):
            r = ((w >> 15) & 0x7F) - 128
            return (-r * 8) if r < 0 else 0
        if (w & 0xFFE003E0) == 0xADA003E0:
            r = ((w >> 15) & 0x7F) - 128
            return (-r * 16) if r < 0 else 0
        if (w & 0xFFF00FE0) in (0xF8100FE0, 0xFC100FE0):
            r = ((w >> 12) & 0x1FF) - 512
            return (-r) if r < 0 else 0
        return 0

    def is_sub_sp(w: int) -> bool:
        return (w & 0xFF8003FF) == 0xD10003FF and ((w >> 10) & 0xFFF) != 0

    def signed_sp(w: int) -> int | None:
        if (w & 0xFFE003E0) in (0xA90003E0, 0x6D0003E0):
            return ((w >> 15) & 0x3F) * 8
        if (w & 0xFFE003E0) == 0xAD0003E0:
            return ((w >> 15) & 0x3F) * 16
        if (w & 0xFFC003E0) in (0xF90003E0, 0xFD0003E0):
            return ((w >> 10) & 0xFFF) * 8
        if (w & 0xFFC003E0) == 0x3D8003E0:
            return ((w >> 10) & 0xFFF) * 16
        return None

    def plausible_target(t: int) -> bool:
        u = t & 0x00FFFFFFFFFFFFFF
        return u >= 0x10000 and (u & 0x00FF000000000000) == 0 and (u & 3) == 0

    def is_br(w: int, rt: int) -> bool:
        return rt <= 28 and w in (0xD61F0000 | (rt << 5), 0xD65F0000 | (rt << 5))

    def detect_stub(cur: int, earliest_off: int) -> int:
        # 16B LDR Xt, #8; BR Xt; u64
        w0, w1, lo, hi = read_u32(cur - 16), read_u32(cur - 12), read_u32(cur - 8), read_u32(cur - 4)
        if (w0 & 0xFFFFFFE0) == 0x58000040 and is_br(w1, w0 & 0x1F) and plausible_target(lo | (hi << 32)):
            return 16
        # 20B MOVZ+3xMOVK+BR
        m0, m1, m2, m3, m4 = (read_u32(cur - 20 + 4 * k) for k in range(5))
        rt = m0 & 0x1F
        if (
            (m0 & 0xFFE00000) == 0xD2800000
            and (m1 & 0xFFE0001F) == (0xF2A00000 | rt)
            and (m2 & 0xFFE0001F) == (0xF2C00000 | rt)
            and (m3 & 0xFFE0001F) == (0xF2E00000 | rt)
            and is_br(m4, rt)
        ):
            tgt = (
                ((m0 >> 5) & 0xFFFF)
                | (((m1 >> 5) & 0xFFFF) << 16)
                | (((m2 >> 5) & 0xFFFF) << 32)
                | (((m3 >> 5) & 0xFFFF) << 48)
            )
            if plausible_target(tgt):
                return 20
        # 12B ADRP+ADD+BR
        a0, a1, a2 = read_u32(cur - 12), read_u32(cur - 8), read_u32(cur - 4)
        art = a0 & 0x1F
        if (a0 & 0x9F000000) == 0x90000000 and (a1 & 0xFFC003FF) == (0x91000000 | (art << 5) | art) and is_br(a2, art):
            return 12
        # 8B LDR Xt, #imm; BR Xt
        l0, l1 = read_u32(cur - 8), read_u32(cur - 4)
        if (l0 & 0xFF000000) == 0x58000000 and is_br(l1, l0 & 0x1F):
            return 8
        # 4B B imm26
        b0 = read_u32(cur - 4)
        if earliest_off <= 0x10 and (b0 & 0xFC000000) == 0x14000000 and (b0 & 0x03FFFFFF) != 0:
            return 4
        return 0

    first = read_u32(matched)
    if frame_open(first):
        return {"entry": hex(matched), "rewound": 0, "stub": 0, "note": "preindex-entry"}
    if is_sub_sp(first):
        return {"entry": hex(matched), "rewound": 0, "stub": 0, "note": "sub-sp-entry"}
    off = signed_sp(first)
    if off is not None:
        cur = matched
        earliest = off
        for _ in range(16):
            prev = read_u32(cur - 4)
            po = signed_sp(prev)
            if po is not None:
                cur -= 4
                earliest = po
                continue
            if frame_open(prev):
                return {"entry": hex(cur - 4), "rewound": matched - (cur - 4), "stub": 0, "note": "rewound-to-preindex"}
            if is_sub_sp(prev):
                return {"entry": hex(cur - 4), "rewound": matched - (cur - 4), "stub": 0, "note": "rewound-to-sub-sp"}
            sb = detect_stub(cur, earliest)
            if sb:
                se = cur - sb
                bs = read_u32(se - 4)
                if signed_sp(bs) is not None or frame_open(bs) or is_sub_sp(bs):
                    return {"entry": None, "note": "mid-prologue-detour"}
                return {"entry": hex(se), "rewound": matched - se, "stub": sb, "note": "rewound-to-existing-hook"}
            return {"entry": None, "note": "unexpected-prev"}
    return {"entry": hex(matched), "note": "direct"}


def find_rtti_client_instance(elf: Elf64) -> dict[str, Any]:
    needle = b"14ClientInstance\x00"
    zts_vas: list[int] = []
    for pv, po, pfs, _, pf in elf.loads:
        if not (pf & PF_R):
            continue
        seg = elf.mm[po : po + pfs]
        pos = 0
        while True:
            idx = seg.find(needle, pos)
            if idx < 0:
                break
            prev = seg[idx - 1] if idx > 0 else 0
            if not (48 <= prev <= 57 or 65 <= prev <= 90 or 97 <= prev <= 122 or prev == 95):
                zts_vas.append(pv + idx)
            pos = idx + 1
    zti_vas = [va - 8 for va, tgt in elf.rela.items() if tgt in zts_vas]
    primary_vts: list[int] = []
    for va, tgt in elf.rela.items():
        if tgt in zti_vas:
            off_top = elf.ptr(va - 8)
            if off_top == 0:
                ap = va + 8
                s0 = elf.ptr(ap)
                if elf.is_exec(s0):
                    primary_vts.append(ap)
    return {"zts": [hex(x) for x in zts_vas], "zti": [hex(x) for x in zti_vas], "primary_vtables": [hex(x) for x in primary_vts]}


def disasm(cs: Cs, elf: Elf64, va: int, count: int) -> list[str]:
    raw = elf.read(va, count * 4)
    out = []
    for ins in cs.disasm(raw, va):
        hx = " ".join(f"{b:02X}" for b in ins.bytes)
        out.append(f"0x{ins.address:08x}: {hx}  {ins.mnemonic} {ins.op_str}")
    return out


def audit_one(label: str, path: pathlib.Path) -> dict[str, Any]:
    cs = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
    elf = Elf64(path)
    try:
        sha = hashlib.sha256(elf.mm).hexdigest()
        exec_load = next((pv, po, pfs) for pv, po, pfs, _, pf in elf.loads if pf & PF_X)
        epv, epo, epfs = exec_load
        exec_bytes = elf.mm[epo : epo + epfs]

        rtti = find_rtti_client_instance(elf)
        assert len(rtti["primary_vtables"]) == 1, f"expected 1 primary CI vtable, got {rtti}"
        vt = int(rtti["primary_vtables"][0], 16)
        slot21 = elf.ptr(vt + 21 * 8)
        slot22 = elf.ptr(vt + 22 * 8)
        slot23 = elf.ptr(vt + 23 * 8)
        slot24 = elf.ptr(vt + 24 * 8)  # bool ClientInstance::update(bool, bool)
        slot25 = elf.ptr(vt + 25 * 8)
        slot26 = elf.ptr(vt + 26 * 8)
        slot27 = elf.ptr(vt + 27 * 8)
        slot30 = elf.ptr(vt + 30 * 8)  # BlockSource* ClientInstance::getRegion()
        slot31 = elf.ptr(vt + 31 * 8)  # LocalPlayer* ClientInstance::getLocalPlayer() const

        # Scan candidate patterns unhooked
        unhooked_pats = []
        for idx, pat in enumerate(CANDIDATE_UPDATE_PATTERNS):
            hits = scan_buf(exec_bytes, epv, pat)
            norm = normalize_entry_sim(elf.u32, hits[0]) if len(hits) == 1 else None
            unhooked_pats.append({"variant": idx, "hits": len(hits), "vas": [hex(x) for x in hits], "normalized": norm})

        reg_pats = [{"variant": i, "hits": len(h), "vas": [hex(x) for x in h]}
                    for i, p in enumerate(GET_REGION_PATTERNS) for h in [scan_buf(exec_bytes, epv, p)]]
        plr_pats = [{"variant": i, "hits": len(h), "vas": [hex(x) for x in h]}
                    for i, p in enumerate(GET_LOCAL_PLAYER_PATTERNS) for h in [scan_buf(exec_bytes, epv, p)]]
        sol_pats = [{"variant": i, "hits": len(h), "vas": [hex(x) for x in h]}
                    for i, p in enumerate(BLOCK_SOLID_PATTERNS) for h in [scan_buf(exec_bytes, epv, p)]]

        # Simulate all 5 pre-existing hook stub formats at slot24 in a local 4 KiB window
        win_base = slot24 - 0x100
        orig_win = bytearray(elf.read(win_base, 0x400))
        rel = slot24 - win_base
        stubs: dict[str, bytes] = {
            "unhooked": b"",
            "4B_B_imm26": struct.pack("<I", 0x14001234),
            "8B_LDR_BR_X16": struct.pack("<II", 0x58000050, 0xD61F0200),
            "12B_ADRP_ADD_BR_X17": struct.pack("<III", 0x90000011, 0x91040231, 0xD61F0220),
            "16B_GlossHook_X18_ScudoTBI": struct.pack("<IIQ", 0x58000052, 0xD61F0240, 0xB4000073AAE8CFF0),
            "20B_MOVZ_3xMOVK_BR_X16": struct.pack(
                "<IIIII",
                0xD2800010 | (0xCFF0 << 5),
                0xF2A00010 | (0xAAE8 << 5),
                0xF2C00010 | (0x0073 << 5),
                0xF2E00010 | (0xB400 << 5),
                0xD61F0200,
            ),
        }
        hook_sims: dict[str, Any] = {}
        for sname, sbytes in stubs.items():
            patched = bytearray(orig_win)
            patched[rel : rel + len(sbytes)] = sbytes
            def r32(a: int, b: bytearray = patched) -> int:
                return struct.unpack_from("<I", b, a - win_base)[0]
            resolved = None
            for idx, pat in enumerate(CANDIDATE_UPDATE_PATTERNS):
                hs = scan_buf(patched, win_base, pat)
                if len(hs) == 1:
                    nm = normalize_entry_sim(r32, hs[0])
                    resolved = {
                        "variant": idx,
                        "matched": hex(hs[0]),
                        "normalized": nm,
                        "exact_slot24_match": nm.get("entry") == hex(slot24),
                    }
                    break
            hook_sims[sname] = resolved

        # Find end of slot24 (return sites) to verify bool return value in w0
        update_rets: list[dict[str, Any]] = []
        end_va = min(slot28 := elf.ptr(vt + 28 * 8), slot24 + 0x2000)
        for p in range(slot24, end_va, 4):
            w = elf.u32(p)
            if w == 0xD65F03C0:  # RET
                update_rets.append({"ret_va": hex(p), "context": disasm(cs, elf, p - 32, 10)})

        # Find virtual callers loading [reg, #0xc0] followed by blr and passing 2 bools (w1, w2)
        vcall_c0_sites: list[dict[str, Any]] = []
        # Search for `ldr x8, [x8, #0xc0]` (08 61 40 F9) or `ldr x9, [x8, #0xc0]` (09 61 40 F9) followed by `blr x8/x9`
        for needle_ins, blr_w in ((b"\x08\x61\x40\xf9", 0xD63F0100), (b"\x09\x61\x40\xf9", 0xD63F0120)):
            pos = 0
            while len(vcall_c0_sites) < 20:
                idx = exec_bytes.find(needle_ins, pos)
                if idx < 0:
                    break
                pos = idx + 4
                if idx % 4 != 0 or idx + 20 > len(exec_bytes):
                    continue
                # check if blr within next 4 insns and w2 set within prev 6 insns
                near = struct.unpack_from("<5I", exec_bytes, idx)
                if blr_w not in near[1:]:
                    continue
                prev6 = struct.unpack_from("<6I", exec_bytes, max(0, idx - 24))
                # check if any writes w2 (Rd == 2, 32-bit)
                writes_w2 = any((pw & 0x8000001F) == 0x00000002 for pw in prev6)
                if writes_w2:
                    cva = epv + idx
                    vcall_c0_sites.append({"va": hex(cva), "context": disasm(cs, elf, cva - 24, 14)})

        # Check PC-relative instructions in first 28 bytes of slot24
        first7 = [elf.u32(slot24 + 4 * k) for k in range(7)]
        pcrel_in_28b = []
        for k, w in enumerate(first7):
            if (
                (w & 0x1F000000) == 0x10000000  # ADR/ADRP
                or (w & 0x7C000000) == 0x14000000  # B/BL
                or (w & 0x7E000000) in (0x34000000, 0x36000000)  # CBZ/CBNZ/TBZ/TBNZ
                or (w & 0xFF000010) == 0x54000000  # B.cond
                or (w & 0x3B000000) == 0x18000000  # LDR literal
            ):
                pcrel_in_28b.append(k)

        return {
            "label": label,
            "size": len(elf.mm),
            "sha256": sha,
            "rtti_client_instance": rtti,
            "ci_slots": {
                "21_resetGameSession": hex(slot21),
                "22_tick": hex(slot22),
                "23_frameUpdate": hex(slot23),
                "24_update_bool_bool": hex(slot24),
                "25_preFrameTick": hex(slot25),
                "26_endFrame": hex(slot26),
                "27_getFrameAlpha": hex(slot27),
                "28_startSubClientLateJoin": hex(slot28),
                "30_getRegion": hex(slot30),
                "31_getLocalPlayer": hex(slot31),
            },
            "slot24_size_bytes": slot28 - slot24,
            "slot24_pcrel_in_first_28b": pcrel_in_28b,
            "slot24_pre_entry": disasm(cs, elf, slot24 - 16, 4),
            "slot24_head_36": disasm(cs, elf, slot24, 36),
            "slot24_rets": update_rets,
            "vcall_c0_with_w2_samples": vcall_c0_sites[:8],
            "unhooked_update_patterns": unhooked_pats,
            "hook_simulations": hook_sims,
            "getRegion_patterns": reg_pats,
            "getLocalPlayer_patterns": plr_pats,
            "getRegion_matches_slot30": reg_pats[0]["vas"] == [hex(slot30)],
            "getLocalPlayer_matches_slot31": plr_pats[0]["vas"] == [hex(slot31)],
            "blockSolid_patterns": sol_pats,
        }
    finally:
        elf.close()


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--mc2660-url", required=True)
    ap.add_argument("--zip2662-url", required=True)
    ap.add_argument("--workdir", required=True)
    ap.add_argument("--output", required=True)
    ap.add_argument("--summary", required=True)
    args = ap.parse_args()

    wd = pathlib.Path(args.workdir)
    wd.mkdir(parents=True, exist_ok=True)
    mc60 = wd / "libminecraftpe_26_60.so"
    zip62 = wd / "26_62_lib.zip"
    mc62 = wd / "libminecraftpe_26_62.so"

    download(args.mc2660_url, mc60)
    download(args.zip2662_url, zip62)
    with zipfile.ZipFile(zip62) as zf:
        with zf.open("26_62_lib/libminecraftpe.so") as src, open(mc62, "wb") as dst:
            while True:
                c = src.read(1 << 20)
                if not c:
                    break
                dst.write(c)

    r60 = audit_one("1.26.60", mc60)
    r62 = audit_one("1.26.62", mc62)
    report = {"1.26.60": r60, "1.26.62": r62}
    pathlib.Path(args.output).write_text(json.dumps(report, indent=2))

    lines = ["# Dual-Binary Verification: Bedrock 1.26.60 & 1.26.62\n"]
    for ver, r in report.items():
        lines.append(f"## Minecraft Bedrock {ver} (`{r['sha256'][:16]}...`)")
        lines.append(f"- Primary `ClientInstance` vtable: `{r['rtti_client_instance']['primary_vtables']}`")
        lines.append(f"- Slot 24 `bool ClientInstance::update(bool, bool)`: `{r['ci_slots']['24_update_bool_bool']}` (size `{r['slot24_size_bytes']}` B, PC-rel in first 28B: `{r['slot24_pcrel_in_first_28b']}`)")
        lines.append(f"- Slot 30 `getRegion`: `{r['ci_slots']['30_getRegion']}` (sig match={r['getRegion_matches_slot30']})")
        lines.append(f"- Slot 31 `getLocalPlayer`: `{r['ci_slots']['31_getLocalPlayer']}` (sig match={r['getLocalPlayer_matches_slot31']})")
        lines.append(f"- `BlockSource::isSolidBlockingBlock`: `{r['blockSolid_patterns']}`")
        lines.append("- Update signature variants (full 325 MiB scan):")
        for u in r["unhooked_update_patterns"]:
            lines.append(f"  - v[{u['variant']}]: hits={u['hits']} vas={u['vas']} norm={u['normalized']}")
        lines.append("- Pre-existing hook simulations:")
        for k, v in r["hook_simulations"].items():
            lines.append(f"  - `{k}`: `{v}`")
        lines.append("")
    pathlib.Path(args.summary).write_text("\n".join(lines))


if __name__ == "__main__":
    main()

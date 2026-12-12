#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only AND MIT
"""Statically inventory class references in a user-provided Java mod JAR.

No code is executed, network requested, or Java runtime started. This reports
constant-pool class references only: reflection, mixin targets expressed as
strings, loader-generated code, native calls and obfuscated names may be missed.
"""
import argparse
import json
import re
import struct
import zipfile
from collections import Counter
from pathlib import Path

MAX_ENTRIES = 50000
MAX_CLASS_SIZE = 16 * 1024 * 1024
MAX_TOTAL_CLASS_SIZE = 128 * 1024 * 1024
GROUPS = {
    "minecraft": ("net/minecraft/", "com/mojang/blaze3d/"),
    "forge": ("net/minecraftforge/", "cpw/mods/"),
    "mixin": ("org/spongepowered/asm/",),
    "openal": ("org/lwjgl/openal/",),
}
DESCRIPTOR = re.compile(r"L([A-Za-z0-9_$/]+)(?:;|<)")


def class_inventory(data):
    if len(data) < 10 or data[:4] != b"\xca\xfe\xba\xbe":
        raise ValueError("invalid class header")
    count = struct.unpack_from(">H", data, 8)[0]
    offset = 10
    utf8 = {}
    class_indexes = []
    class_entries = {}
    member_entries = []
    name_types = {}
    descriptor_indexes = []
    index = 1

    def take(n):
        nonlocal offset
        if n < 0 or offset + n > len(data):
            raise ValueError("truncated constant pool")
        result = data[offset:offset + n]
        offset += n
        return result

    def u2():
        return int.from_bytes(take(2), "big")

    while index < count:
        tag = take(1)[0]
        if tag == 1:
            size = u2()
            # JVM uses modified UTF-8; ASCII internal names/descriptors decode
            # unchanged; invalid sequences are replaced, not executed.
            utf8[index] = take(size).decode("utf-8", errors="replace")
        elif tag in (3, 4):
            take(4)
        elif tag in (5, 6):
            take(8)
            index += 1
        elif tag == 7:
            name_index = u2()
            class_indexes.append(name_index)
            class_entries[index] = name_index
        elif tag in (8, 19, 20):
            take(2)
        elif tag in (9, 10, 11):
            member_entries.append((tag, u2(), u2()))
        elif tag in (17, 18):
            take(4)
        elif tag == 12:
            name, descriptor = u2(), u2()
            name_types[index] = (name, descriptor)
            descriptor_indexes.append(descriptor)
        elif tag == 15:
            take(3)
        elif tag == 16:
            descriptor_indexes.append(u2())
        else:
            raise ValueError("unsupported constant-pool tag")
        index += 1

    refs = set()
    for i in class_indexes + descriptor_indexes:
        text = utf8.get(i, "")
        if text.startswith("[") or text.startswith("(") or text.startswith("L"):
            refs.update(DESCRIPTOR.findall(text))
        elif i in class_indexes:
            refs.add(text)
    members = set()
    for tag, owner_index, name_type_index in member_entries:
        owner = utf8.get(class_entries.get(owner_index, -1))
        pair = name_types.get(name_type_index)
        if owner is None or pair is None or pair[0] not in utf8 or pair[1] not in utf8:
            raise ValueError("invalid member reference")
        members.add((owner, utf8[pair[0]], utf8[pair[1]], "field" if tag == 9 else "method"))
    return refs, members


def class_refs(data):
    return class_inventory(data)[0]


def audit(path):
    references = {name: Counter() for name in GROUPS}
    member_references = {name: Counter() for name in GROUPS}
    failures = []
    classes = 0
    total = 0
    with zipfile.ZipFile(path) as archive:
        entries = archive.infolist()
        if len(entries) > MAX_ENTRIES:
            raise ValueError("too many archive entries")
        for entry in entries:
            if not entry.filename.endswith(".class") or entry.is_dir():
                continue
            if entry.file_size > MAX_CLASS_SIZE:
                raise ValueError("class exceeds size limit")
            total += entry.file_size
            if total > MAX_TOTAL_CLASS_SIZE:
                raise ValueError("class data exceeds total size limit")
            classes += 1
            try:
                refs, members = class_inventory(archive.read(entry))
            except (ValueError, EOFError, zipfile.BadZipFile) as exc:
                failures.append({"class": entry.filename, "error": str(exc)})
                continue
            for ref in refs:
                for name, prefixes in GROUPS.items():
                    if ref.startswith(prefixes):
                        references[name][ref.replace("/", ".")] += 1
            for owner, member, descriptor, kind in members:
                for name, prefixes in GROUPS.items():
                    if owner.startswith(prefixes):
                        key = f"{kind} {owner.replace('/', '.')}#{member} {descriptor}"
                        member_references[name][key] += 1
    return {
        "jar": Path(path).name,
        "class_files": classes,
        "class_parse_failures": failures,
        "references_by_family": {name: dict(sorted(counts.items())) for name, counts in references.items()},
        "members_by_family": {name: dict(sorted(counts.items())) for name, counts in member_references.items()},
        "limitations": "Static constant-pool references only; reflection, mixin string targets, obfuscation and runtime behavior may be missed.",
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("jar", type=Path, help="local trusted mod JAR; it is not executed")
    args = parser.parse_args()
    try:
        result = audit(args.jar)
    except (OSError, ValueError, zipfile.BadZipFile) as exc:
        parser.exit(2, f"Audit failed: {exc}\n")
    print(json.dumps(result, indent=2))
    return 1 if result["class_parse_failures"] else 0


if __name__ == "__main__":
    raise SystemExit(main())

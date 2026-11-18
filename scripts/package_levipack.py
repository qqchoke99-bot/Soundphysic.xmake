#!/usr/bin/env python3
import argparse
import json
import re
import stat
import struct
import sys
import time
import zipfile
from pathlib import Path

VALUE_PATTERN = re.compile(
    r'^\s*inline\s+constexpr\s+std::string_view\s+'
    r'(Name|Author|Description|Version)\s*=\s*"((?:\\.|[^"\\])*)";\s*$'
)
LIBRARY_NAME = "libSPZR.so"

# Standard Unix external attributes so both java.util.zip.ZipInputStream and
# strict native Android file managers / libarchive extractors treat every entry
# (including manifest.json) as a normal regular file.
EXT_ATTR_REGULAR_FILE = (stat.S_IFREG | 0o644) << 16
EXT_ATTR_SHARED_LIB = (stat.S_IFREG | 0o755) << 16


def metadata(path: Path) -> dict:
    values = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        m = VALUE_PATTERN.match(line)
        if m:
            values[m.group(1)] = bytes(m.group(2), "utf-8").decode("unicode_escape")
    missing = [k for k in ("Name", "Author", "Description", "Version") if not values.get(k)]
    if missing:
        raise ValueError("Missing metadata: " + ", ".join(missing))
    return values


def build_manifest(v: dict, entry_name: str = LIBRARY_NAME) -> dict:
    return {
        "type": "preload-native",
        "name": v["Name"],
        "author": v["Author"],
        "description": v["Description"],
        "version": v["Version"],
        "entry": entry_name,
        "icon": "icon.png",
        "overwrite_files": ["icon.png"],
        "overwrite_folders": [],
    }


def _dos_date_time(epoch_seconds: float) -> tuple[int, int, int, int, int, int]:
    t = time.gmtime(max(epoch_seconds, 315532800.0))  # >= 1980-01-01 UTC
    return (t.tm_year, t.tm_mon, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec & ~1)


def _write_entry(z: zipfile.ZipFile, arcname: str, data: bytes,
                 date_time: tuple[int, int, int, int, int, int],
                 external_attr: int) -> None:
    info = zipfile.ZipInfo(filename=arcname, date_time=date_time)
    info.compress_type = zipfile.ZIP_DEFLATED
    info.create_system = 3
    info.create_version = 20
    info.extract_version = 20
    info.flag_bits = 0
    info.external_attr = external_attr
    info.extra = b""
    z.writestr(info, data, compress_type=zipfile.ZIP_DEFLATED, compresslevel=9)


def _validate_elf_if_present(data: bytes, entry_name: str) -> None:
    if not data.startswith(b"\x7fELF"):
        return
    if len(data) < 64:
        raise RuntimeError(f"Truncated ELF binary in {entry_name}")
    ei_class, ei_data = data[4], data[5]
    e_type, e_machine = struct.unpack_from("<HH", data, 16)
    if ei_class != 2 or ei_data != 1 or e_type != 3 or e_machine not in (183, 62):
        raise RuntimeError(
            f"Unexpected ELF header in {entry_name}: class={ei_class} data={ei_data} "
            f"type={e_type} machine={e_machine}"
        )


def package(library: Path, icon: Path, version_header: Path, license_path: Path,
            notice_path: Path, output: Path, entry_name: str = LIBRARY_NAME) -> None:
    for p in (library, icon, version_header, license_path, notice_path):
        if not p.is_file():
            raise FileNotFoundError(p)
    if not entry_name or "/" in entry_name or "\\" in entry_name or not entry_name.endswith(".so"):
        raise ValueError(f"Invalid entry_name: {entry_name!r}")

    lib_bytes = library.read_bytes()
    if not lib_bytes:
        raise ValueError(f"Empty library file: {library}")
    _validate_elf_if_present(lib_bytes, entry_name)

    manifest = build_manifest(metadata(version_header), entry_name=entry_name)
    manifest_bytes = (json.dumps(manifest, indent=2, ensure_ascii=False) + "\n").encode("utf-8")

    output.parent.mkdir(parents=True, exist_ok=True)
    output.unlink(missing_ok=True)
    spp_license = license_path.parent / "SPP-LICENSE.txt"

    now_ts = time.time()
    entries: list[tuple[str, bytes, tuple[int, int, int, int, int, int], int]] = [
        ("manifest.json", manifest_bytes, _dos_date_time(now_ts), EXT_ATTR_REGULAR_FILE),
        (entry_name, lib_bytes, _dos_date_time(min(library.stat().st_mtime, now_ts)), EXT_ATTR_SHARED_LIB),
        ("icon.png", icon.read_bytes(), _dos_date_time(min(icon.stat().st_mtime, now_ts)), EXT_ATTR_REGULAR_FILE),
        ("LICENSE", license_path.read_bytes(), _dos_date_time(min(license_path.stat().st_mtime, now_ts)), EXT_ATTR_REGULAR_FILE),
        ("NOTICE", notice_path.read_bytes(), _dos_date_time(min(notice_path.stat().st_mtime, now_ts)), EXT_ATTR_REGULAR_FILE),
    ]
    if spp_license.is_file():
        entries.append((
            "SPP-LICENSE.txt",
            spp_license.read_bytes(),
            _dos_date_time(min(spp_license.stat().st_mtime, now_ts)),
            EXT_ATTR_REGULAR_FILE,
        ))

    expected = {name for name, _, _, _ in entries}
    with zipfile.ZipFile(output, "w", zipfile.ZIP_DEFLATED, compresslevel=9, allowZip64=False) as z:
        for name, data, dt, attr in entries:
            _write_entry(z, name, data, dt, attr)

    with zipfile.ZipFile(output, "r") as z:
        bad_entry = z.testzip()
        if bad_entry is not None:
            raise RuntimeError(f"Corrupt ZIP entry detected: {bad_entry}")
        if set(z.namelist()) != expected:
            raise RuntimeError("Unexpected package entries")
        so_entries = [n for n in z.namelist() if n.lower().endswith(".so")]
        if so_entries != [entry_name]:
            raise RuntimeError(f"Expected single root .so {entry_name!r}, got {so_entries!r}")
        for info in z.infolist():
            if info.flag_bits & 0x08:
                raise RuntimeError(f"Unexpected streaming data descriptor on {info.filename}")
            mode = (info.external_attr >> 16) & 0xFFFF
            if not stat.S_ISREG(mode):
                raise RuntimeError(f"Missing S_IFREG mode on {info.filename}: 0o{mode:o}")
        parsed = json.loads(z.read("manifest.json").decode("utf-8"))
        if parsed != manifest or z.getinfo(entry_name).file_size != len(lib_bytes):
            raise RuntimeError("Package validation failed")
    print(output.resolve())


def main() -> int:
    p = argparse.ArgumentParser()
    p.add_argument("--library", type=Path, required=True)
    p.add_argument("--icon", type=Path, required=True)
    p.add_argument("--version-header", type=Path, required=True)
    p.add_argument("--license", type=Path, required=True)
    p.add_argument("--notice", type=Path, required=True)
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--entry-name", type=str, default=LIBRARY_NAME,
                   help="Shared library filename inside .levipack and manifest entry (default: libSPZR.so)")
    a = p.parse_args()
    try:
        package(a.library.resolve(), a.icon.resolve(), a.version_header.resolve(),
                a.license.resolve(), a.notice.resolve(), a.output.resolve(),
                entry_name=a.entry_name)
    except Exception as e:
        print(str(e), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

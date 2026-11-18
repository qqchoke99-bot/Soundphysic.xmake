#!/usr/bin/env python3
import argparse
import json
import re
import sys
import zipfile
from pathlib import Path

VALUE_PATTERN = re.compile(
    r'^\s*inline\s+constexpr\s+std::string_view\s+'
    r'(Name|Author|Description|Version)\s*=\s*"((?:\\.|[^"\\])*)";\s*$'
)
LIBRARY_NAME = "libSPZR.so"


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


def package(library: Path, icon: Path, version_header: Path, license_path: Path,
            notice_path: Path, output: Path, entry_name: str = LIBRARY_NAME) -> None:
    for p in (library, icon, version_header, license_path, notice_path):
        if not p.is_file():
            raise FileNotFoundError(p)
    if not entry_name or "/" in entry_name or "\\" in entry_name or not entry_name.endswith(".so"):
        raise ValueError(f"Invalid entry_name: {entry_name!r}")
    manifest = build_manifest(metadata(version_header), entry_name=entry_name)
    output.parent.mkdir(parents=True, exist_ok=True)
    output.unlink(missing_ok=True)
    spp_license = license_path.parent / "SPP-LICENSE.txt"
    expected = {"manifest.json", entry_name, "icon.png", "LICENSE", "NOTICE"}
    with zipfile.ZipFile(output, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        z.writestr("manifest.json", json.dumps(manifest, indent=2, ensure_ascii=False) + "\n")
        z.write(library, entry_name)
        z.write(icon, "icon.png")
        z.write(license_path, "LICENSE")
        z.write(notice_path, "NOTICE")
        if spp_license.is_file():
            z.write(spp_license, "SPP-LICENSE.txt")
            expected.add("SPP-LICENSE.txt")
    with zipfile.ZipFile(output) as z:
        if set(z.namelist()) != expected:
            raise RuntimeError("Unexpected package entries")
        parsed = json.loads(z.read("manifest.json"))
        if parsed != manifest or z.getinfo(entry_name).file_size != library.stat().st_size:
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

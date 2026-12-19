#!/usr/bin/env bash
# Ship the sources that produced a build, as a .zip, every single time.
#
# This is not a duplicate of snapshot_sources.sh. That one protects the *workspace*
# (fast, local, excludes the vendor tree). This one produces the artifact the user
# receives: self-contained, so the version can be rebuilt from the zip alone without
# going near a session that may have rolled back.
#
# Standing rule from the user: every new version ships a source zip.
#
# Usage: scripts/ship_source_zip.sh [version]
#   version defaults to include/spzr/Version.hpp.
#
# Writes: /home/user/SPZR-EFX-<version>-source.zip

set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$root"

ver="${1:-}"
if [ -z "$ver" ]; then
    ver="$(grep -oE '"0\.[0-9]+\.[0-9]+\.[0-9]+[^"]*"' include/spzr/Version.hpp | head -1 | tr -d '"')"
fi
[ -n "$ver" ] || { echo "zip: cannot determine version" >&2; exit 1; }

# Everything a rebuild needs, including the vendored engine and the reference headers
# the mod links against. Absence of any of these means the zip is a lie.
required=(src/audio/OpenAlSoftEfx.cpp src/audio/FmodMasterEfxBridge.cpp
          src/audio/FmodSourceTap.cpp src/audio/FmodSourceOcclusion.cpp
          src/audio/PushSourceRenderer.cpp src/bedrock/SignatureResolver.cpp
          src/bedrock/BedrockRuntime.cpp src/bedrock/Arm64Reloc.hpp src/bedrock/InlineHook.cpp
          src/spr/AcousticEvaluator.cpp
          include/spr/DirectionalRoomAnalysis.hpp include/spr/RoomAcousticController.hpp
          include/spr/SppRoomMeasurement.hpp include/spzr/AcousticPermission.hpp
          tests/CMakeLists.txt tests/efx_reverb_audible_test.cpp
          tests/directional_room_controller_test.cpp
          tests/efx_gate_lifecycle_integration_test.cpp
          tests/newer_support_2660_test.cpp
          newer-support/VersionNewerSupport.hpp newer-support/Version2670.hpp newer-support/BedrockNewerSupport.hpp
          newer-support/README.md research/BEDROCK_26_60_RE.md
          CMakeLists.txt include/spzr/Version.hpp
          assets/NOTICE assets/LICENSE assets/SPP-LICENSE.txt assets/icon.png
          docs/SPP-STAGE1.md docs/SPZR-VS-RESOUND.md docs/SPZR-VS-SOUNDPHYSICZ.md
          third_party/preloader/include/pl/Logger.hpp
          third_party/preloader/include/pl/ModMenu.hpp
          vendor/openal-soft-full/CMakeLists.txt)
missing=0
for f in "${required[@]}"; do
    [ -e "$f" ] || { echo "zip: MISSING $f" >&2; missing=1; }
done
[ "$missing" -eq 0 ] || { echo "zip: refusing to ship an incomplete source archive" >&2; exit 1; }

out="${2:-$root/backups/SPZR-EFX-${ver}-source.zip}"
mkdir -p "$(dirname "$out")"
rm -f "$out"

# -x patterns are matched against the paths as stored, which are prefixed with the
# parent directory, so the exclusions carry that prefix too.
python3 - "$out" "$ver" <<'PY'
import os, sys, zipfile

out, ver = sys.argv[1], sys.argv[2]
base = "SPZR-EFX-" + ver
skip_dirs = {"build", "build-host", "build-host-OFF", "build-host-ON",
             "build-android", "build-android-og", "build-android-ns",
             "backups", "dist", "deliverables", "release", ".git",
             "__pycache__", ".cache", "out"}
skip_files = {"sources_latest.tgz"}

count = 0
with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for dirpath, dirnames, filenames in os.walk("."):
        dirnames[:] = sorted(d for d in dirnames if d not in skip_dirs)
        for name in sorted(filenames):
            if name in skip_files:
                continue
            full = os.path.join(dirpath, name)
            arc = os.path.join(base, os.path.relpath(full, "."))
            z.write(full, arc)
            count += 1
print("zip: %d files" % count)
PY

# Read it back: a zip nobody listed is a zip nobody should trust.
listing="$(mktemp)"
python3 -c "
import sys, zipfile
with zipfile.ZipFile(sys.argv[1]) as z:
    for n in z.namelist(): print(n)
" "$out" > "$listing"

for f in "${required[@]}"; do
    if ! grep -qxF "SPZR-EFX-${ver}/$f" "$listing"; then
        echo "zip: $f did not make it into the archive" >&2
        rm -f "$out" "$listing"
        exit 1
    fi
done
entries="$(wc -l < "$listing")"
rm -f "$listing"

echo "zip: $out"
echo "zip: entries=$entries"
echo "zip: size=$(stat -c%s "$out")"
echo "zip: sha256=$(sha256sum "$out" | cut -d' ' -f1)"

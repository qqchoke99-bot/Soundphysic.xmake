#!/usr/bin/env bash
# Snapshot every source tree this project needs to rebuild itself, right after a
# successful build.
#
# Why this exists: the workspace has rolled back mid-session more than once and taken
# src/, assets/ and even the NDK with it. Two specific losses cost real time - a
# re-typed 0.1.4.9 change set, and a comparison doc that was written minutes after the
# tarball and therefore was not in it. The rule now: never write "done" until the
# sources you just built are in a tarball that somebody has listed back out.
#
# Usage: scripts/snapshot_sources.sh [version]
#   version defaults to whatever include/spzr/Version.hpp says.
#
# Writes:
#   /home/user/spzr_backup/sources_<ver>.tgz   full tree, no build dirs
#   /home/user/spzr_backup/sources_latest.tgz  copy of the above
#   prints the file list count and the sha256 so the caller can paste it into a report.

set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$root"

ver="${1:-}"
if [ -z "$ver" ]; then
    ver="$(grep -oE '"0\.[0-9]+\.[0-9]+\.[0-9]+[^"]*"' include/spzr/Version.hpp | head -1 | tr -d '"')"
fi
if [ -z "$ver" ]; then
    echo "snapshot: cannot determine version" >&2
    exit 1
fi

# Files whose absence has already broken a delivery once. Checked before and after the
# archive is written, because a snapshot that silently misses one of these is worse
# than no snapshot: it looks like a backup.
required=(src/audio/OpenAlSoftEfx.cpp src/audio/FmodMasterEfxBridge.cpp
          src/bedrock/BedrockRuntime.cpp src/bedrock/Arm64Reloc.hpp src/bedrock/InlineHook.cpp
          src/spr/AcousticEvaluator.cpp tests/CMakeLists.txt tests/efx_reverb_audible_test.cpp
          CMakeLists.txt include/spzr/Version.hpp assets/NOTICE assets/LICENSE assets/icon.png
          docs/SPZR-VS-RESOUND.md docs/SPZR-VS-SOUNDPHYSICZ.md)
missing=0
for f in "${required[@]}"; do
    [ -e "$f" ] || { echo "snapshot: MISSING $f" >&2; missing=1; }
done
if [ "$missing" -ne 0 ]; then
    echo "snapshot: refusing to write an incomplete archive" >&2
    exit 1
fi

mkdir -p "$root/backups"
out="${2:-$root/backups/sources_${ver}.tgz}"
tmp="${out}.tmp"

tar czf "$tmp" \
    --exclude=build --exclude=build-host --exclude=build-android \
    --exclude=backups --exclude=dist --exclude=deliverables --exclude=release --exclude=out \
    --exclude=vendor/openal-soft --exclude=vendor/openal-soft-full \
    --exclude=.git --exclude=__pycache__ \
    .

# Verify by reading it back, not by trusting tar's exit code.
# List once into a file: piping `tar tzf | grep -q` makes grep exit early, tar takes
# SIGPIPE, and with pipefail set the whole check reports a false failure. That cost a
# debugging round the first time this script ran, so the listing is materialised.
listing="$(mktemp)"
tar tzf "$tmp" > "$listing"
for f in "${required[@]}"; do
    if ! grep -qxF "./$f" "$listing"; then
        echo "snapshot: $f did not make it into the archive" >&2
        rm -f "$tmp" "$listing"
        exit 1
    fi
done
count="$(wc -l < "$listing")"
rm -f "$listing"

mv "$tmp" "$out"
cp "$out" "$root/backups/sources_latest.tgz"

echo "snapshot: $out"
echo "snapshot: entries=$count"
echo "snapshot: sha256=$(sha256sum "$out" | cut -d' ' -f1)"

# The vendored OpenAL tree is excluded above because it is large and pristine; it has
# its own archive. Warn loudly if that archive is gone, since vendor/ alone will not
# rebuild the mod.
if [ ! -s /home/user/spzr_backup/openal-full.tgz ]; then
    echo "snapshot: WARNING openal-full.tgz is missing; vendor/ would not be restorable" >&2
fi

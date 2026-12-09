#!/bin/bash
# build.sh: fresh build of vwmkdir.skprx with VitaSDK (Linux or WSL). Output: build/vwmkdir.skprx,
# build/stubs/ (stub libraries for vwMkdirGetStats) and build/build-manifest.json.
# BUILD_DIR selects the parent for isolated work. OUTPUT_DIR selects the published files.
set -euo pipefail
export VITASDK=${VITASDK:-$HOME/vitasdk}; export PATH=$VITASDK/bin:$PATH
HERE=$(cd "$(dirname "$0")" && pwd)
parent=${BUILD_DIR:-$HERE/build}
OUT=${OUTPUT_DIR:-$HERE/build}
mkdir -p -- "$parent" "$OUT"
parent=$(cd -- "$parent" && pwd -P)
OUT=$(cd -- "$OUT" && pwd -P)
B=$(mktemp -d -- "$parent/.vwmkdir.XXXXXXXX")
printf 'work directory: %s\n' "$B" >&2
cd "$B"
cmake "$HERE" > cmake.log
make > make.log 2>&1 || { cat make.log; exit 1; }
test -s vwmkdir.skprx
commit=$(git -C "$HERE" rev-parse HEAD 2>/dev/null || echo unknown)
dirty=$(git -c core.autocrlf=input -C "$HERE" status --porcelain --untracked-files=no 2>/dev/null | grep -q . && echo true || echo false)
{
  echo "{"
  echo "  \"component\": \"vwmkdir\","
  echo "  \"source_commit\": \"$commit\","
  echo "  \"dirty\": $dirty,"
  echo "  \"built_utc\": \"$(date -u +%Y-%m-%dT%H:%M:%SZ)\","
  echo "  \"compiler\": \"$(arm-vita-eabi-gcc --version | head -1)\","
  echo "  \"cmake\": \"$(cmake --version | head -1)\","
  echo "  \"vitasdk\": \"$VITASDK\","
  echo "  \"vita_elf_create_sha256\": \"$(sha256sum "$(command -v vita-elf-create)" | cut -d' ' -f1)\","
  echo "  \"outputs\": {"
  first=1
  for f in vwmkdir.skprx vwmkdir.velf stubs/libvwmkdir_stub.a stubs/libvwmkdirForKernel_stub.a; do
    [ -f "$f" ] || continue
    [ $first = 1 ] || echo ","
    printf '    "%s": {"sha256": "%s", "bytes": %s}' "$f" "$(sha256sum "$f" | cut -d' ' -f1)" "$(stat -c %s "$f")"
    first=0
  done
  echo; echo "  }"
  echo "}"
} > build-manifest.json
mkdir -p "$OUT/stubs"
cp vwmkdir.skprx vwmkdir.velf "$OUT/"
cp stubs/*.a "$OUT/stubs/"
cp build-manifest.json "$OUT/"
cat build-manifest.json

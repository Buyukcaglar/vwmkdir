#!/bin/bash
# build.sh: fresh build of vwmkdir.skprx with VitaSDK (Linux or WSL). Output: build/vwmkdir.skprx,
# build/stubs/ (stub libraries for vwMkdirGetStats) and build/build-manifest.json.
# The set is published as a whole by publish_build.py: bundles/<id>/ keeps every build, the output
# directory holds the newest, and after a failed newest build it has no manifest.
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
SEQ=$(python3 "$HERE/publish_build.py" number "$OUT")
STAGE=""; DONE=0
on_exit() {
  local rc=$?
  [ "$DONE" = 1 ] && return 0
  [ "$rc" -ne 0 ] || rc=1
  set +e
  [ -z "$STAGE" ] || rm -rf -- "$STAGE"   # this build's own stage only
  python3 "$HERE/publish_build.py" fail "$OUT" "$SEQ"
  echo "BUILD FAILED (exit $rc); logs in $B; $OUT holds no current build unless a newer one set it" >&2
  exit "$rc"
}
trap on_exit EXIT
trap 'exit 143' INT TERM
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
  for f in vwmkdir.skprx vwmkdir.velf stubs/*.a; do
    [ -f "$f" ] || continue
    [ $first = 1 ] || echo ","
    printf '    "%s": {"sha256": "%s", "bytes": %s}' "$f" "$(sha256sum "$f" | cut -d' ' -f1)" "$(stat -c %s "$f")"
    first=0
  done
  echo; echo "  }"
  echo "}"
} > build-manifest.json
STAGE=$(mktemp -d -- "$OUT/.stage.XXXXXXXX")
mkdir "$STAGE/stubs"
cp vwmkdir.skprx vwmkdir.velf build-manifest.json "$STAGE/"
cp stubs/*.a "$STAGE/stubs/"
python3 "$HERE/publish_build.py" publish "$STAGE" "$OUT" "$SEQ"
STAGE=""; DONE=1
cat build-manifest.json

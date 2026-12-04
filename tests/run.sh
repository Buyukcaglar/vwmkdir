#!/bin/bash
# Host equivalence tests for vwmkdir_core (Linux/WSL, gcc). Builds three variants and runs each:
# plain -O2, ASan+UBSan, and TSan (TSan run under setarch -R when available). Exit status is
# nonzero if any build or run fails, or if a sanitizer could not start.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${OUT:-$HERE/../build-host}
mkdir -p "$OUT"
SRC="$HERE/test_core.c $HERE/../vwmkdir_core.c"
CFLAGS="-std=gnu11 -Wall -Wextra -Werror -g -pthread"
rc=0
run() {  # name, then the command
  local name=$1; shift
  echo "== $name"
  if "$@" > "$OUT/$name.log" 2>&1; then
    tail -n 3 "$OUT/$name.log"; echo "== $name: PASS"
  else
    tail -n 30 "$OUT/$name.log"; echo "== $name: FAIL"; rc=1
  fi
}
gcc $CFLAGS -O2 -o "$OUT/test_core" $SRC
gcc $CFLAGS -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -o "$OUT/test_core_asan" $SRC
gcc $CFLAGS -O1 -fsanitize=thread -o "$OUT/test_core_tsan" $SRC
run plain "$OUT/test_core"
run asan-ubsan "$OUT/test_core_asan"
if command -v setarch > /dev/null; then
  run tsan setarch "$(uname -m)" -R env TSAN_OPTIONS=halt_on_error=1 "$OUT/test_core_tsan"
else
  run tsan env TSAN_OPTIONS=halt_on_error=1 "$OUT/test_core_tsan"
fi
# Mutants: each deliberately broken core must make the plain test fail.
mutant() {  # name, sed expression applied to vwmkdir_core.c
  local name=$1 expr=$2
  sed "$expr" "$HERE/../vwmkdir_core.c" > "$OUT/core_$name.c"
  if cmp -s "$HERE/../vwmkdir_core.c" "$OUT/core_$name.c"; then echo "== mutant $name: sed did not apply"; rc=1; return; fi
  gcc $CFLAGS -O2 -I"$HERE/.." -o "$OUT/mut_$name" "$HERE/test_core.c" "$OUT/core_$name.c"
  if "$OUT/mut_$name" > "$OUT/mut_$name.log" 2>&1; then echo "== mutant $name: NOT detected"; rc=1
  else echo "== mutant $name: detected ($(grep -c '^FAIL' "$OUT/mut_$name.log") failed checks)"; fi
}
mutant no_hdr 's/+ F16(fs, VWM_FS_HDR)//'
mutant no_rewrite_check 's/if (!all_zero(buf, F32(fs, VWM_FS_UNIT))) {/if (0) {/'
mutant error_swallowed 's/\*ret = r;/*ret = 0;/'
mutant off_by_one_last 's/uint32_t last = cluster_bytes \/ unit - 1;/uint32_t last = cluster_bytes \/ unit;/'
mutant no_slot_release_on_error 's/__atomic_store_n(&k->slots\[slot\].thid, 0, __ATOMIC_RELEASE);/;/'
mutant strict_any_cluster 's/unit == 512 \&\& spc == 128/unit == 512/'
# A sanitizer that failed to initialise prints no test summary: treat that as a failure.
for n in plain asan-ubsan tsan; do
  grep -q "checks, 0 failures" "$OUT/$n.log" || { echo "== $n: no passing summary"; rc=1; }
done
exit $rc

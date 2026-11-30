#!/usr/bin/env bash
# Build test/kbe_probe.c with and without hoisting, run each pattern, and count
# the calls to alaska.HF with a gdb breakpoint. A row passes if its output is
# the same as the output of a clang build without alaska.
# usage: test/kbe_probe.sh PREFIX OUTDIR   (PREFIX = an alaska install prefix)
set -u
prefix=${1:?usage: kbe_probe.sh PREFIX OUTDIR}
out=${2:?usage: kbe_probe.sh PREFIX OUTDIR}
src="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/kbe_probe.c"
mkdir -p "$out"

clang -O3 -I"$prefix/include" "$src" -o "$out/base" || exit 1
"$prefix/bin/alaska" -O3 "$src" -o "$out/hoist" > "$out/hoist.build.log" 2>&1 || exit 1
"$prefix/bin/alaska" -O3 --alaska-no-hoist "$src" -o "$out/nohoist" > "$out/nohoist.build.log" 2>&1 || exit 1

cat > "$out/count.gdb" <<'GDB'
set $n = 0
set breakpoint pending on
break alaska.HF
commands
silent
set $n = $n + 1
continue
end
run
printf "FAULTS %d\n", $n
info program
GDB

fail=0
printf '%-8s %-7s %-16s %7s %-6s %s\n' variant pattern exit faults result output
for variant in hoist nohoist; do
  for pattern in array list hot atomic cas; do
    log="$out/$variant-$pattern.gdb"
    LD_LIBRARY_PATH="$prefix/lib" gdb -nx -q -batch -x "$out/count.gdb" \
      --args "$out/$variant" "$pattern" > "$log" 2>&1
    faults=$(sed -n 's/^FAULTS //p' "$log")
    status=$(grep -oE 'exited (normally|with code [0-9]+)|SIGSEGV' "$log" | head -1)
    result=$(grep -E "^$pattern " "$log")
    want=$("$out/base" "$pattern")
    verdict=PASS
    [ "$result" = "$want" ] || { verdict=FAIL; fail=1; }
    printf '%-8s %-7s %-16s %7s %-6s %s\n' "$variant" "$pattern" "${status:-?}" "$faults" "$verdict" "$result"
  done
done
exit $fail

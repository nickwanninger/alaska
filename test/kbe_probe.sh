#!/usr/bin/env bash
# Build test/kbe_probe.c with and without hoisting, run each pattern, and count
# the calls to alaska.HF with a gdb breakpoint. A row passes if its output is
# the same as the output of a clang build without alaska.
# Then run test/kbe_service.c under the handle fault emulation (ALASKA_KBE) and
# compare the fault statistics with the expected values.
# usage: test/kbe_probe.sh PREFIX OUTDIR   (PREFIX = an alaska install prefix)
set -u
prefix=${1:?usage: kbe_probe.sh PREFIX OUTDIR}
out=${2:?usage: kbe_probe.sh PREFIX OUTDIR}
dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
src="$dir/kbe_probe.c"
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

# kbe_service: 4096 objects of 16 bytes (64 KiB) with HIDs 1 to 4096, walked
# 3 times in allocation order. budget_kb=64 holds all of them; budget_kb=63
# does not, so FIFO eviction faults once per cohort per pass:
#   hid:64     65 cohorts (HID 0 is not an object)  -> 3 * 65
#   epoch:64   64 cohorts                           -> 3 * 64
#   hid:1      4096 cohorts                         -> 3 * 4096
#   hid:4096   2 cohorts, the first over the budget -> 3 * 2
#   page:4096  25 pages of the heap (budget 32 KiB) -> 3 * 25
#   cofault:64 pass 1 faults each handle and learns 64 clusters -> 4096 + 2 * 64
# Each pass makes all 4096 handles valid again: 12288 fault_handles.
# With measure=1 the fault counts are the same. A row can also give the
# expected prefetch_handles, used_handles and unused_handles: the walk uses
# each prefetched handle before its cohort is evicted, so for hid:64
# prefetch = used = 3 * (4096 - 65) and unused = 0.
"$prefix/bin/alaska" -O3 "$dir/kbe_service.c" -o "$out/service" > "$out/service.build.log" 2>&1 || exit 1
echo
printf '%-46s %7s %13s %-20s %-6s\n' spec faults fault_handles prefetch/used/unused result
while read -r spec want_faults want_handles want_prefetch want_used want_unused; do
  ALASKA_KBE="$spec" ALASKA_KBE_STATS="$out/service.stats" LD_LIBRARY_PATH="$prefix/lib" \
    "$out/service" > "$out/service.out" 2>&1
  faults=$(grep -oE ' faults=[0-9]+' "$out/service.stats" | cut -d= -f2)
  handles=$(grep -oE 'fault_handles=[0-9]+' "$out/service.stats" | cut -d= -f2)
  prefetch=$(grep -oE 'prefetch_handles=[0-9]+' "$out/service.stats" | cut -d= -f2)
  used=$(grep -oE ' used_handles=[0-9]+' "$out/service.stats" | cut -d= -f2)
  unused=$(grep -oE 'unused_handles=[0-9]+' "$out/service.stats" | cut -d= -f2)
  verdict=PASS
  [ "$(cat "$out/service.out")" = "service 25159680" ] || verdict=FAIL
  [ "$faults" = "$want_faults" ] && [ "$handles" = "$want_handles" ] || verdict=FAIL
  if [ -n "$want_prefetch" ]; then
    [ "$prefetch" = "$want_prefetch" ] && [ "$used" = "$want_used" ] && [ "$unused" = "$want_unused" ] || verdict=FAIL
  fi
  [ $verdict = PASS ] || fail=1
  printf '%-46s %7s %13s %-20s %-6s\n' "$spec" "$faults" "$handles" "$prefetch/$used/$unused" "$verdict"
done <<'CASES'
strategy=hid:64,budget_kb=0 0 0
strategy=hid:64,budget_kb=64 0 0
strategy=hid:64,budget_kb=63 195 12288
strategy=epoch:64,budget_kb=63 192 12288
strategy=hid:1,budget_kb=64 0 0
strategy=hid:1,budget_kb=63 12288 12288
strategy=hid:4096,budget_kb=63 6 12288
strategy=page:4096,budget_kb=32 75 12288
strategy=cofault:64,budget_kb=63 4224 12288
strategy=hid:64,budget_kb=63,measure=1 195 12288 12093 12093 0
strategy=epoch:64,budget_kb=63,measure=1 192 12288 12096 12096 0
strategy=hid:64,budget_kb=0,measure=1 0 0 0 0 0
CASES
exit $fail

#!/usr/bin/env bash
# j2me interpreter microbenchmark — interleaved, deterministic.
#
# ── Why not just time a game ────────────────────────────────────────────────
# Timing the emulator on a real game does not measure the interpreter. Games
# are frame-rate-limited: they spin or sleep against a wall-clock deadline, so
# a faster interpreter does more waiting rather than less work. A change
# measured at 4.8x here moved Bejeweled from 1.09s to 0.84s of user CPU, and
# moved Spore Origins not at all. Use the games to check for regressions
# (tools/survey.sh); use this to measure the interpreter.
#
# ── Why interleaved ─────────────────────────────────────────────────────────
# Never compare two builds by running all of one, then all of the other. User
# CPU time tracks core frequency, so a block run right after a compile reads
# high and a block run after an idle gap reads low. A change once measured
# that way as "47% faster" was 2.0x when measured properly — and the same
# baseline binary timed 2.00s in one block and 1.05s in another. This script
# runs the binaries round-robin within each round so drift hits all of them
# equally, and reports the median.
#
# ── The benchmarks ──────────────────────────────────────────────────────────
#   CallBench  3M iterations x 4 Java-to-Java calls — the invoke path.
#   LoopBench  the same arithmetic with zero calls — the control. It should
#              stay flat for any change confined to the call path; if both
#              move together, you measured something else.
#
# Both are deterministic: fixed iteration counts, no clock, no I/O.
#
# ── Usage ───────────────────────────────────────────────────────────────────
#   run.sh ../build/j2me                       # one build
#   run.sh ../build/j2me /tmp/j2me.baseline    # compare; first is the ref
#   run.sh -n 9 ../build/j2me                  # more rounds (default 5)
#   run.sh -b CallBench ../build/j2me          # one benchmark
set -uo pipefail

cd "$(dirname "$0")"

rounds=5
benches=()

while [ $# -gt 0 ]; do
    case "$1" in
        -n) rounds=$2; shift 2 ;;
        -b) benches+=("$2"); shift 2 ;;
        -h|--help) sed -n '2,/^set -uo/p' "$0" | sed 's/^# \?//;$d'; exit 0 ;;
        --) shift; break ;;
        -*) echo "run.sh: unknown option $1" >&2; exit 2 ;;
        *)  break ;;
    esac
done

[ $# -ge 1 ] || { echo "run.sh: need at least one j2me binary (see -h)" >&2; exit 2; }
[ ${#benches[@]} -gt 0 ] || benches=(CallBench VirtBench FieldBench ArrayBench AllocBench LoopBench)

# GNU time, for user CPU. bash's builtin `time` cannot be redirected per-run.
TIME=/usr/bin/time
[ -x "$TIME" ] || { echo "run.sh: $TIME not found (install GNU time)" >&2; exit 1; }

bins=("$@")
for b in "${bins[@]}"; do
    [ -x "$b" ] || { echo "run.sh: not executable: $b" >&2; exit 1; }
done
for j in "${benches[@]}"; do
    [ -f "$j.jar" ] || { echo "run.sh: $j.jar missing — run build.sh" >&2; exit 1; }
done

samples=$(mktemp) || exit 1
trap 'rm -f "$samples"' EXIT

# One sample: user CPU seconds for one run. The VM writes its stub report to
# stderr, so fold stderr into the pipe (where GNU time also writes) and keep
# only the bare number.
# A benchmark may ship a <name>.env of KEY=VALUE lines (AllocBench uses it to
# pin the collection count with J2ME_GC_FORCE_EVERY, so GC work does not drift
# with the allocation threshold).
sample() {
    local envs=()
    [ -f "$2.env" ] && while read -r kv; do
        case "$kv" in ''|'#'*) ;; *) envs+=("$kv") ;; esac
    done < "$2.env"
    env "${envs[@]+"${envs[@]}"}" \
        "$TIME" -f "%U" "$1" "$2.jar" --headless --quiet 2>&1 >/dev/null \
        | grep -E '^[0-9]+\.[0-9]+$' | tail -1
}

echo "warming up..."
for b in "${bins[@]}"; do sample "$b" "${benches[0]}" >/dev/null; done

for r in $(seq "$rounds"); do
    printf 'round %d/%d\r' "$r" "$rounds" >&2
    for j in "${benches[@]}"; do
        for i in "${!bins[@]}"; do
            t=$(sample "${bins[$i]}" "$j")
            [ -n "$t" ] && echo "$j $i $t" >> "$samples"
        done
    done
done
printf '                 \r' >&2

for j in "${benches[@]}"; do
    echo
    echo "=== $j — $rounds rounds, user CPU seconds ==="
    printf '  %-3s %7s %7s %7s %8s  %s\n' "#" "min" "med" "max" "vs #1" "binary"
    ref=""
    for i in "${!bins[@]}"; do
        stats=$(grep "^$j $i " "$samples" | awk '{print $3}' | sort -n \
                | awk '{a[NR]=$1} END{ if (NR) printf "%.2f %.2f %.2f", a[1], a[int((NR+1)/2)], a[NR] }')
        [ -n "$stats" ] || { printf '  %-3s %7s  %s\n' "$((i+1))" "n/a" "${bins[$i]}"; continue; }
        read -r mn md mx <<< "$stats"
        [ -z "$ref" ] && ref=$md
        speedup=$(awk -v r="$ref" -v m="$md" 'BEGIN{ printf (m>0 ? "%.2fx" : "n/a"), r/m }')
        printf '  %-3s %7s %7s %7s %8s  %s\n' "$((i+1))" "$mn" "$md" "$mx" "$speedup" "${bins[$i]}"
    done
done
echo

#!/usr/bin/env bash
#
# Headless regression harness. Drives every case in cases.csv:
#   1. Boots the runtime --headless with the case's args.
#   2. Captures a PPM via --ppm.
#   3. Diffs against the matching golden under goldens/.
#
# Modes:
#   ./run.sh           — run every case, fail on diff > tolerance.
#   ./run.sh capture   — (re)generate goldens from current behaviour;
#                        commits later become regressions if they
#                        change the framebuffer.
#   ./run.sh <name>    — run a single case by name.
#
# Determinism caveat: J2ME games seed RNG from currentTimeMillis. We
# truncate runs to small tick counts where this rarely matters and use
# a 2 % per-pixel tolerance. Any case with >2 % flake on rerun should
# get a smaller tick count, scripted keys to land on a deterministic
# screen, or be excluded.

set -uo pipefail

REPO=$(cd "$(dirname "$0")/../.." && pwd)
RUNTIME="$REPO/runtime/build-prof/j2me"
HARNESS_DIR=$(cd "$(dirname "$0")" && pwd)
CASES="$HARNESS_DIR/cases.csv"
GOLDENS="$HARNESS_DIR/goldens"
DIFF="$HARNESS_DIR/diff_ppm.py"

if [ ! -x "$RUNTIME" ]; then
    echo "missing runtime binary: $RUNTIME" >&2
    echo "build it first: cmake --build runtime/build-prof --target j2me" >&2
    exit 2
fi

mode="${1:-run}"
single=""
case "$mode" in
    capture) ;;
    run) ;;
    *) single="$mode"; mode="run" ;;
esac

mkdir -p "$GOLDENS"

run_case() {
    local name="$1" jar="$2" res="$3" ticks="$4" tick_ms="$5" keys="$6" tol="$7"
    local jar_path="$REPO/$jar"
    local out="$GOLDENS/${name}.ppm"
    local cur="/tmp/regress.$name.ppm"

    if [ ! -f "$jar_path" ]; then
        printf "%-30s SKIP missing jar: %s\n" "$name" "$jar"
        return 0
    fi

    local args=()
    [ -n "$res" ]    && args+=( --resolution "$res" )
    [ -n "$keys" ]   && args+=( --keys "${keys//|/,}" )
    args+=( --headless --ticks "$ticks" --tick-ms "$tick_ms" --quiet )

    rm -f "$cur"
    ASAN_OPTIONS=detect_leaks=0 \
        timeout 30 "$RUNTIME" "$jar_path" "${args[@]}" --ppm "$cur" \
        > /dev/null 2>"/tmp/regress.$name.err"
    local rc=$?

    if [ ! -f "$cur" ]; then
        printf "%-30s FAIL no PPM produced (rc=%d)\n" "$name" "$rc"
        tail -5 "/tmp/regress.$name.err" | sed 's/^/    /' >&2
        return 1
    fi

    if [ "$mode" = "capture" ]; then
        cp "$cur" "$out"
        printf "%-30s CAPTURED %s\n" "$name" "$(stat -c %s "$out") bytes"
        return 0
    fi

    if [ ! -f "$out" ]; then
        printf "%-30s NEW (no golden — run: ./run.sh capture)\n" "$name"
        return 1
    fi

    local result
    if result=$(python3 "$DIFF" "$out" "$cur" "$tol" 2>&1); then
        printf "%-30s %s\n" "$name" "$result"
        return 0
    else
        printf "%-30s %s\n" "$name" "$result"
        return 1
    fi
}

fail=0
total=0
# Skip the header row, then split on commas while respecting that the
# CSV's `keys` column never contains a literal comma (we use `|`).
while IFS=, read -r name jar res ticks tick_ms keys tol; do
    [ "$name" = "name" ] && continue
    [ -z "$name" ] && continue
    if [ -n "$single" ] && [ "$single" != "$name" ]; then continue; fi
    total=$((total + 1))
    run_case "$name" "$jar" "$res" "$ticks" "$tick_ms" "$keys" "$tol" || fail=$((fail + 1))
done < "$CASES"

echo
echo "ran $total, failed $fail"
[ "$fail" -eq 0 ]

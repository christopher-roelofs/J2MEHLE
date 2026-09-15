#!/usr/bin/env bash
# Opcode conformance tests.
#
# Each JAR exercises one bytecode feature and ends by throwing a marker
# exception. athrow reports the throwable's *runtime type*, so the class name
# in the log is the verdict — no println, no RMS, nothing else to depend on.
# A test that fails throws a differently-named marker; a test that hits an
# unimplemented opcode never throws at all and the expected name is simply
# absent.
#
# These assert behaviour. bench/ measures speed; tools/survey.sh checks real
# games. Keep the three separate.
#
# Usage:  run.sh [path/to/j2me]      (default: ../build/j2me)
set -uo pipefail

cd "$(dirname "$0")"
BIN=${1:-../build/j2me}
[ -x "$BIN" ] || { echo "run.sh: not executable: $BIN" >&2; exit 2; }

# test -> the marker class name that means success
TESTS=(CastTest WideTest JsrTest)
expected() {
    case "$1" in
        CastTest) echo 'CastTest$PASS_checkcast' ;;
        WideTest) echo 'WideTest$PASS_wide' ;;
        # JsrTest is hand-assembled and cannot define its own classes, so it
        # borrows two java.lang names the VM stubs on demand.
        JsrTest)  echo 'ArithmeticException' ;;
    esac
}

fail=0
for t in "${TESTS[@]}"; do
    [ -f "$t.jar" ] || { printf '  MISS  %-10s (%s.jar not built — run build.sh)\n' "$t" "$t"; fail=1; continue; }
    got=$(timeout 60 "$BIN" "$t.jar" --headless --ticks 50 --quiet 2>&1 >/dev/null \
          | grep -oE 'uncaught JvmException: [A-Za-z_$]+' | head -1 | sed 's/.*: //')
    want=$(expected "$t")
    if [ "$got" = "$want" ]; then
        printf '  PASS  %s\n' "$t"
    else
        printf '  FAIL  %-10s expected %s, got %s\n' "$t" "$want" "${got:-<no marker thrown>}"
        fail=1
    fi
done

[ $fail -eq 0 ] && echo "all ${#TESTS[@]} opcode tests passed"
exit $fail

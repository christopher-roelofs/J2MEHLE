#!/usr/bin/env bash
# Rebuild the opcode test JARs. They are committed (a few hundred bytes each)
# so run.sh works without a JDK; run this after editing src/ and commit the
# result alongside.
#
# --release 7 for the javac-built ones, matching bench/build.sh: no
# invokedynamic, which the interpreter does not implement.
#
# JsrTest is different. No compiler available to us emits jsr/ret — javac
# dropped it in Java 6 and refuses --release below 7 — so its class file is
# hand-assembled by src/JsrTest.mkclass.py, which needs only Python.
set -euo pipefail

cd "$(dirname "$0")"

command -v jar >/dev/null || { echo "build.sh: jar not found" >&2; exit 1; }

# ── javac-built tests ───────────────────────────────────────────────────────
if command -v javac >/dev/null; then
    rm -rf classes && mkdir -p classes
    javac --release 7 -nowarn -d classes src/CastTest.java src/WideTest.java
    for n in CastTest WideTest; do
        printf 'MIDlet-1: %s, , %s\n' "$n" "$n" > "classes/$n.mf"
        ( cd classes && jar cfm "../$n.jar" "$n.mf" "$n.class" $(ls "$n"\$*.class 2>/dev/null) )
        echo "built $n.jar"
    done
    rm -rf classes
else
    echo "build.sh: javac not found — keeping the committed CastTest/WideTest jars" >&2
fi

# ── hand-assembled test ─────────────────────────────────────────────────────
( cd src && python3 JsrTest.mkclass.py >/dev/null
  printf 'MIDlet-1: JsrTest, , JsrTest\n' > jsr.mf
  jar cfm ../JsrTest.jar jsr.mf JsrTest.class
  rm -f jsr.mf JsrTest.class )
echo "built JsrTest.jar"

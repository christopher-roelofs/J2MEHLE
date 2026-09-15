#!/usr/bin/env bash
# Rebuild the benchmark JARs from src/.
#
# The JARs are committed (they are under a kilobyte each) so run.sh works on
# machines without a JDK. Run this after editing a .java, and commit the
# result alongside it.
#
# --release 7 keeps the class files in CLDC's era: no invokedynamic, so no
# lambdas and no indy-based string concatenation, neither of which the
# interpreter implements.
#
# Usage:  build.sh [BenchName ...]     (default: every .java in src/)
set -euo pipefail

cd "$(dirname "$0")"

command -v javac >/dev/null || { echo "build.sh: javac not found" >&2; exit 1; }
command -v jar   >/dev/null || { echo "build.sh: jar not found"   >&2; exit 1; }

names=("$@")
if [ ${#names[@]} -eq 0 ]; then
    for f in src/*.java; do names+=("$(basename "$f" .java)"); done
fi

rm -rf classes && mkdir -p classes
srcs=()
for n in "${names[@]}"; do srcs+=("src/$n.java"); done
javac --release 7 -nowarn -d classes "${srcs[@]}"

for n in "${names[@]}"; do
    # MIDlet-1: <display name>, <icon>, <main class> — the third field is what
    # detect_midlet_class() reads out of the manifest.
    printf 'MIDlet-1: %s, , %s\n' "$n" "$n" > "classes/$n.mf"
    # $n$*.class picks up nested classes (VirtBench's Op/Add/Xor/Base/Derived).
    ( cd classes && jar cfm "../$n.jar" "$n.mf" "$n.class" $(ls "$n"\$*.class 2>/dev/null) )
    echo "built $n.jar"
done

rm -rf classes

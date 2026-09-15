# Interpreter microbenchmarks

Deterministic, invoke-heavy workloads for measuring interpreter changes.
`./run.sh -h` has the full rationale; the short version:

- **Real games don't measure the interpreter.** They're frame-rate-limited, so
  a faster interpreter spends the time waiting instead. Use `tools/survey.sh`
  to catch regressions in games; use this to measure the interpreter.
- **Always interleave.** User CPU time tracks core frequency, so running all of
  build A then all of build B compares clock states as much as code. `run.sh`
  round-robins the binaries within each round and reports medians.
- **Read the ratio, not the absolute.** Absolutes move with machine state —
  the same pair of builds measured 3.23s/0.69s on an idle machine and
  10.33s/2.17s under load, both 4.7x.

```sh
./build.sh                                  # only after editing src/*.java
./run.sh ../build/j2me                      # single build
./run.sh ../build/j2me /tmp/j2me.baseline   # compare; first is the reference
./run.sh -n 9 -b CallBench ../build/j2me    # more rounds / one benchmark
```

The JARs are committed (under 1 KB each) so this runs without a JDK.

## Benchmarks

| | what it does | reads as |
|---|---|---|
| `CallBench` | 3M iterations × 4 Java-to-Java calls | the invoke path |
| `VirtBench` | 2M iterations × 2 interface + 1 virtual call | dispatch / inline cache |
| `FieldBench` | 2M iterations of getfield/putfield + getstatic/putstatic | field access |
| `ArrayBench` | 400K iterations allocating 3 arrays + an `ldc` string | array + constant-pool paths |
| `AllocBench` | 100K allocations with 4 MB of live `byte[]` | allocation and GC marking |
| `LoopBench` | the same arithmetic as CallBench, zero calls | control — should stay flat |

A benchmark may ship a `<name>.env` of `KEY=VALUE` lines that `run.sh` applies
to its runs. `AllocBench.env` pins `J2ME_GC_FORCE_EVERY` so the collection
count is fixed rather than drifting with the allocation threshold.

`LoopBench` is the part that makes a result trustworthy. A change confined to
the call path should move `CallBench` and leave `LoopBench` alone. If both
move by similar factors, whatever you measured wasn't the call path.

## Reference results

Frame/invoke allocation rework (arena-backed `Frame` + allocation-free
`invoke_into`), versus the build before it, 5 interleaved rounds:

| | baseline | + cached `getenv` | + slot arena |
|---|---|---|---|
| CallBench | 10.33 | 5.06 | **2.17** (4.8x) |
| LoopBench | 0.65 | 0.67 | 0.57 (1.1x) |

Same changes on Bejeweled (4000 ticks, interleaved): 1.09 → 0.95 → 0.84s.
Spore Origins: no measurable change. That gap between 4.8x here and ~1.3x
there is the frame-rate limiting, not a measurement error — the win shows up
as headroom, which matters most on the slow targets (Android, wasm).

## Adding a benchmark

Drop a `.java` in `src/` with a no-arg constructor and a `startApp()` — these
aren't MIDlets, `VM::run` only needs those two. End `startApp()` with a throw
so the green thread dies and the VM exits. Keep it free of clocks, I/O, and
anything whose iteration count depends on timing. Then `./build.sh` and commit
the JAR alongside the source.

Worth adding when someone works on those paths: field access (`getfield` /
`getstatic` quickening), allocation and GC pressure, and `ldc` string
interning.

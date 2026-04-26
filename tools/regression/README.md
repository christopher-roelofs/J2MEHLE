# Headless screenshot regression harness

Boots each JAR in `cases.csv` headless, dumps a PPM, and diffs against
the matching golden under `goldens/`. Catches accidental rendering
changes when you touch interpreter / graphics / heap code.

## Layout

```
tools/regression/
├── cases.csv     test definitions (CSV)
├── run.sh        driver
├── diff_ppm.py   pixel diff (no ImageMagick dep)
└── goldens/      checked-in expected PPMs
```

## Usage

```sh
# build the runtime first
cmake --build runtime/build-prof --target j2me

# run all cases
tools/regression/run.sh

# regenerate every golden from current behaviour (after an intentional
# rendering change — review the diffs in your VCS before committing)
tools/regression/run.sh capture

# run / capture a single case by name
tools/regression/run.sh aoe-frame5
tools/regression/run.sh capture lumines-menu
```

## Adding a new case

Append a row to `cases.csv`:

```
name,jar,resolution,ticks,tick_ms,keys,tolerance_pct
```

* `name`     — short ID; used as the golden filename stem
* `jar`      — path relative to the repo root
* `resolution` — `WxH` or empty (lets the runtime / config.json pick)
* `ticks`    — number of `flush()` calls before the runtime exits
* `tick_ms`  — ms slept per tick (use 0 for fastest replay)
* `keys`     — `|`-separated key names (e.g. `FIRE|FIRE|DOWN|FIRE`)
                — internally translated to `--keys`'s comma form
* `tolerance_pct` — max % of pixels allowed to differ (RGB epsilon = 4)

Then `tools/regression/run.sh capture <name>` to seed its golden.

## Determinism

J2ME games seed RNG from `currentTimeMillis`. Two strategies for
reliable goldens:

1. **Capture early.** Frame 1–10 is usually pre-game, no animation.
2. **Drive into a static screen.** Use `keys` to land on a menu
   that doesn't animate (Lumines' main menu, AOE's title).

If a case flakes >2 % across reruns, lower its `ticks`, add scripted
keys to land on a deterministic screen, or drop it.

## Why PPM, not PNG

P6 PPM is uncompressed — easy to parse without dependencies, easy to
diff pixel-for-pixel. The runtime already supports `--ppm` natively.
Storage cost is bounded (~225 KB per 240×320 capture); checked-in
goldens for the seed 6 cases total ~1 MB.

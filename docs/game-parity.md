# Game-parity verification

`apsim` routes are only useful if the simulator reproduces what real Geometry Dash
does. This document describes the tooling that replays a route inside the game,
the corpus that was checked, and the simulation divergences it uncovered.

## Tooling

Two pieces, both added by this PR:

* `tools/gd_replay_mod/` — a small Geode mod for GD 2.2091. It hooks
  `PlayLayer::update` and, for every trial, feeds the recorded button bits through
  `handleButton` and steps the game exactly `1/tps` seconds at a time. Everything
  is driven from a queue file, so **one game process replays many routes**; each
  route gets a fresh level load. Per trial it reports whether the player died
  (with the killing object), completed the level, or ran out of ticks, and it can
  log a full per-tick trace (`--log-from`, `--log-to`), including the mode bitmask
  (`md`: 1 dart, 2 ship, 4 ball, 8 swing, 16 bird, 32 robot, 64 spider) and the
  mini flag.
* `tools/gd_replay.py` — the driver. It writes the queue, launches GD headless,
  waits for the per-trial results, converts them to JSON, and optionally attaches
  metadata from `routes/meta.json`. `--no-lock` skips taking `sisyphus/gd.lock`
  when the caller already holds it.

Build it against a Geode SDK the same way any other mod is built
(`GEODE_SDK=<sdk> ninja -C build-win`), drop the `.geode` into
`geode/mods/`, and delete `geode/unzipped/local.apt-replay` afterwards — Geode
serves a cached unzip and will otherwise silently keep the old binary.

Two dumps help when a route disagrees: `APT_DUMP_OBJ` + `APT_DUMP_FROM/TO` +
`APT_DUMP_FILE` prints every object the player touches (id, rect, rotation) for
a tick window, and `APT_DUMP_JUMP` + `APT_JUMP_FILE` prints every button press
with the velocity before and after it. `APT_DUMP_FILE`/`APT_JUMP_FILE` take a
Windows-style path because the game writes them (`Z:\tmp\x.txt` lands in the
host's `/tmp/x.txt`). Note the player `x` in those dumps is the position before
that tick's motion, while `y` and `yv` are after it.

Annotation on a full trace: `t` tick, `b1` button, `x`/`y` player position,
`yv` y velocity, `rot` rotation, `ud` upside-down, `md` mode, `mini`, `dead`,
`complete`, `killerUid`/`killerId`.

## Corpus

Routes come from the two pinned level lists (`AREDL` top 500, `ILL` top 500).
`apsim` finds a start position for 396 + 143 = **539 distinct (level, tps)** pairs;
495 run at 240 TPS, the rest are non-standard rates (60, 241, 242, 243, 247, 251,
254, 257, 266, 276, 300, 347, 360, 400, 405, 406, 420, 480, 540, 720, 840, 1025).

Batches of 8–17 routes are replayed in one GD process at 3–8.5× realtime; the
game lock (`sisyphus/gd.lock`) is held for a batch and released between batches.

## Results

300 of 539 routes have been replayed in the game so far:

| result | routes | share |
| --- | --- | --- |
| complete (game agrees) | 236 | 78.7% |
| dead (game kills the player) | 49 | 16.3% |
| incomplete (alive when the route ends) | 15 | 5.0% |

`incomplete` is not a failure: the route ran out of ticks while the player was
still alive (levels without an end wall, or macros that stop before the end).

## Divergences

Census of all 45 dead routes: 26 first diverge on a jump tick, 13 elsewhere,
4 on a portal tick, 1 on a gravity flip and 1 never diverges (collision).

### Grounded cube jump: the velocity table is right, the gravity step is off by one

The impulse is measurable directly: the mod dumps every press
(`APT_DUMP_JUMP=1 APT_JUMP_FILE=…`), and pairing those with the simulator's
trace gives the game's velocity per speed. 69 grounded cube jumps across five
speeds say the table already matches:

| speed | game's impulse | `p.yStart` in `sim/physics.cpp` |
|------:|------:|------:|
| 0.7 | 10.62 | 10.620032 |
| 0.9 | 11.18 | 11.180031776 |
| 1.1 | 11.42 | 11.420032 |
| 1.3 | 11.23 | 11.230032 |
| 1.6 | 11.23 | 11.230032 |

What differs is the **tick the impulse lands on**: the game leaves the new
velocity untouched for that tick's motion (`m_yVelocity` is 11.18 right after
the press, upright and upside down, at every speed above), while the
simulator's first tick already has a gravity step subtracted (10.964). A jump
is therefore 0.216 (one 0.9 × 0.24 step) slower in the simulator for the whole
arc — 0.0486 lower per tick at 240 TPS, worse at lower TPS. 22 of 22 sampled
jumps show exactly that ±0.216, and it is the largest census bucket, but it is
deliberately **not patched here**: a change of that size moves every trajectory
in the corpus, so the routed pairs have to be re-solved in the same change, not
before it.

The same dump yields the game's orb and pad impulses for free, useful against
the orb table in `sim/physics.cpp`: 8.05 (yellow orb at 0.9), 8.086 and 4.472
(pink orb at 1.3 and 1.6), 15.0 and 15.497 (pads at 1.3 and 1.6).

One route does not fit: `92269608@240` presses at t=214 with the traces
identical up to that tick and gets 10.62 at a spot where every other 0.9 route
gets 11.18, which is 0.126 lower after one tick (0.560 × 0.225) and puts it
into the spikes at t=317. 10.62 is exactly 0.95 × 11.18 and exactly the
0.7-speed row, so the suspects are a speed portal the game has not applied yet
or a scaled-jump state (small cube); the level does start small and the dump
does not report mini by box size, so this stays open.

### The wave portal fires one tick early (`66137361@480`)

Both sides report the same activation rect — the bounding box of the 45°-
rotated 30×30 portal, `1921.29 136.29 42.43 42.43` — so it is *when* the
touch is processed, not geometry. The simulator leaves the cube mode at
t=3178, the game at t=3179, and the game dies at t=3347. A blanket +1 tick is
wrong: `97380154@240` switches on the same tick in both. The export's `rot`
was verified against the value the game reports in-process, so a rotation
mismatch cannot explain a one-tick difference either.

### Upside-down small cube against a ceiling edge (`131112558@266`)

The game drops ground support when the player's right edge (7891.7) crosses the
ceiling's right edge (7890.0) and the player falls 1.82 in one tick; the
simulator keeps it attached. The one clear collision divergence.

### Ball portal, later death (`97380154@240`)

Both switch to ball at t=6612 and positions differ by 0.07 the tick after; the
game dies at t=6718. The portal touched there is not the ball portal at
x=11038 (the player is at x=11023), so it is the 36×36 game-mode object at
x=10977; the exact object is still unidentified.

## Reproducing

```sh
# one route, full per-tick trace
python3 tools/gd_replay.py --out /tmp/one.json --work-dir /tmp/gdwork \
    --log-from 0 --log-to 2000 path/to/route.txt

# many routes in one game process (the shape used for the corpus)
python3 tools/gd_replay.py --out /tmp/batch.json --work-dir /tmp/gdwork \
    sisyphus/routes/{4125776,12169905,19680667}.gdr.json
```

Batches are what make this cheap: GD boots once per batch and each route only
costs its own replay time, so 8–17 routes per process run at 3–8.5× realtime.

The mod must be built for GD 2.2091 (`ninja -C build-win`) and copied into
`…/geode/mods/`; delete `…/geode/unzipped/local.apt-replay` afterwards so Geode
re-extracts it.

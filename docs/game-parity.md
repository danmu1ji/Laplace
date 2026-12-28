# Game-parity verification

`apsim` routes are only useful if real Geometry Dash agrees with them. This
document describes the tool that replays a route inside the game, how far its
verdicts can be trusted, and what has been checked with it.

## Tooling

* `tools/gd_replay_mod/`: a Geode mod for GD 2.2091. Each route gets a reset
  level, is stepped exactly `1/tps` seconds at a time, and is reported as
  `complete`, `dead` (with the killing object) or `incomplete`. One game process
  replays many routes from a queue file. `--log-from`/`--log-to` log every tick
  (mode bitmask `md`: 1 wave, 2 ship, 4 ball, 8 swing, 16 ufo, 32 robot,
  64 spider).
* `tools/gd_replay.py`: the driver. It writes the queue, launches GD, collects
  the results and writes them as JSON.

Both are for a separate copy of the game, never the Steam install.

`APT_DUMP_OBJ` + `APT_DUMP_FROM/TO` + `APT_DUMP_FILE` prints the objects of one
id near the player for a tick window. `APT_DUMP_JUMP` + `APT_JUMP_FILE` prints
each press with the velocity at the start and at the end of that tick. The file
variables take a Windows path (`Z:\tmp\x.txt` is the host's `/tmp/x.txt`).

## What a verdict depends on

The replay loop is not normal play, so three things have to be imitated. Getting
any of them wrong kills routes that are fine.

* **Input is queued** (`queueButton`, as real input and our mod do). GD then
  applies it inside `update()`, after that step's portals. `handleButton()`
  before `update()` applies it first.
* **Cocos actions are advanced every tick.** The loop renders no frames. The
  dash spin is a cocos action, and `stopDashing()` copies the icon's rotation to
  the player, so without this the player leaves every cube or ball dash
  unrotated. The end-of-level animation also needs it.
* **Nothing carries over between trials.** Held and queued buttons are released
  and running actions are removed before each reset.

The driver also:

* hides every other mod for the run (only `geode.node-ids` and the replay mod
  load), because our mod hooks `destroyPlayer` and `levelComplete`;
* reports `error` instead of a verdict when a non-240 rate did not get its step
  patch;
* refuses a game directory under `steamapps`, and skips routes with a start-state
  `.setup`.

`complete` means GD's own end-of-level check fired with no `destroyPlayer` call.
As a check on the tool, six routes with all input removed die, and the same six
cut to half length report `incomplete`.

Results are **not fully deterministic**. Some levels die at different ticks in
identical runs (see below), so repeat a `dead` before treating it as a
simulator bug, and expect that a single `complete` on such a level may not
repeat.

## Results

The first pass recorded 366 (level, tps) routes: 290 `complete`, 60 `dead`,
16 `incomplete`. That pass used a harness with the input and dash bugs above, so
its failures were re-run:

| recorded | re-run | complete now | still not |
| --- | ---: | ---: | ---: |
| `dead` | 60 | 49 | 11 |
| `incomplete` | 16 | 15 | 1 |
| `complete` (random sample) | 28 | 28 | 0 |

The other 262 recorded `complete` routes have **not** been re-run with the fixed
harness. Of the 28 sampled, 12 ran on the final build and 16 on the build with
queued input but no action stepping.

## The 12 routes that still fail

Each ran three times on the final build. None of these is explained yet, so none
should be read as a proven simulator bug.

| route | verdict (ticks over the runs) | first difference from `apsim` |
| --- | --- | --- |
| `108708033` | dead 18641 | tick 18624, GD leaves the ground |
| `122196131` | dead **4338 / 4477** | tick 4319, ufo velocity |
| `122941596` | dead **10664 / 15685** | none before a death at 10602 |
| `123730441` | dead 598 | tick 442, velocity sign |
| `127865552` | **incomplete / dead 14846** | ends 2 units short in x |
| `134942736` | dead 11632 | tick 11571, GD lands, `apsim` falls |
| `139508889` | dead **10804 to 10865** | tick 10519, ufo gravity flip |
| `144087103` | dead 10579 | none |
| `147802805` | dead 6414 | tick 6246, x differs by 2 |
| `4125776` | dead 3757 | tick 3524, x differs by 2 |
| `52919433` | dead 6348 | tick 6316, wave velocity sign |
| `90853661` | dead 13911 | none |

"First difference" comes from one fully logged run, compared tick by tick.
"None" means position matched to the death, which points at collision or at
something that moves differently.

## Withdrawn findings

An earlier version of this document reported these. All were artifacts of the old
harness. On the final build the routes complete, and GD matches `apsim` at the
ticks in question:

* jump impulse applied one tick late (also a logging error: the velocity was read
  before `update()`); 146 grounded cube presses now have identical tick-end
  velocity;
* jump strength lagging one tick across a speed portal (`92269608`);
* wave portal firing one tick early (`66137361`);
* mini cube losing ground at a ceiling edge (`131112558`);
* ball portal drift and later death (`97380154`).

## Running it

Build against a Geode SDK. The build does not install the mod:

```sh
GEODE_SDK=<sdk> cmake -S tools/gd_replay_mod -B <build> -G Ninja <toolchain flags> -DFMT_MODULE=OFF
ninja -C <build>
```

If configure fails on C++ module scanning, add
`-DCMAKE_POLICY_DEFAULT_CMP0155=OLD`. Copy the `.geode` into the test copy's
`geode/mods/` and delete `geode/unzipped/local.apt-replay`, or Geode keeps
running the old binary.

```sh
# one route, with a per-tick trace
python3 tools/gd_replay.py --out /tmp/one.json --work-dir /tmp/gdwork \
    --log-from 0 --log-to 2000 path/to/route.txt

# many routes in one game process
python3 tools/gd_replay.py --out /tmp/batch.json --work-dir /tmp/gdwork \
    sisyphus/routes/{4125776,12169905,19680667}.gdr.json
```

`APT_GD_DIR` selects the game copy. The driver takes `sisyphus/gd.lock` itself,
so wrapping it in `flock` needs `--no-lock` or it deadlocks.

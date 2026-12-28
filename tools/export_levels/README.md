# Level export & route-sweep tooling

Reusable tooling for exporting pinned-list Geometry Dash levels through real
GD 2.2091 under Proton, then solving and replay-verifying routes with
`sisyphus/bin/apsim_baseline`.

No level data or route data is stored in this directory. Exports/raw strings
live under `sisyphus/work/export/` (gitignored / not committed), and routes
live under `sisyphus/routes/`.

## Components

- `download_levels.py` — politely downloads Boomlings `downloadGJLevel22.php`
  raw level strings for every ID in `sisyphus/lists/aredl_top500.json` and
  `sisyphus/lists/ill_top500_22.json` that lacks `sisyphus/levels/<id>.objects.jsonl`.
  Sequential with a generic User-Agent, configurable delay (default 0.32s),
  retries/backoff, and resumable `download_status.json`.
- `batch_exporter/` — temporary Geode mod `local.apt-batch-exporter` (source +
  CMake/mod.json) that loads each queued level in real GD via
  `PlayLayer::scene(level, false)`, calls the repo's `ap::buildWorld` /
  `ap::writeWorld`, writes `<id>.objects.jsonl`, and exits.
- `run_batch_export.py` — resumable runner: builds a queue from the pinned lists
  and `download_status.json`, launches `GeometryDash.exe` with Proton, enforces
  boot/level timeouts, and stops on `batch_done`. Refuses GD/compatdata paths
  inside a Steam install or library. Aborts early if Steam is not
  running (GD exits rc=1 without the Steam client).
- `link_exports.py` — symlinks new `exported/*.objects.jsonl` files into
  `sisyphus/levels/` and can write an IDs file of exported-but-unrouted levels.
- `sweep_routes.py` — solves each ID with `apsim_baseline solve` (beam 200,
  20s budget by default), verifies with standalone `apsim replays --from huge`
  semantics, and saves only verified routes as `routes/<id>@<tps>.txt`
  without overwriting existing routes.

## Typical workflow

```bash
S=/path/to/Laplace/sisyphus
T=/path/to/Laplace/Laplace/tools/export_levels

# 1. Download missing raw strings (polite sequential client)
python3 "$T/download_levels.py" --sisyphus-dir "$S"

# 2. Build the temporary Geode mod. Requires GEODE_SDK plus the Windows
#    clang-cl / Ninja / xwin-sdk workspace (see .test_env/batch_exporter/build-win
#    and .test_env/build-win for the configured CMake cache/flags). Keep the
#    build directory outside git.
cmake -S "$T/batch_exporter" -B /tmp/apt_batch_build -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$XWIN_SDK/clang-msvc-sdk/clang-cl-msvc.cmake" \
  -DSPLAT_DIR="$XWIN_SDK/splat" -DHOST_ARCH=x86_64 \
  -DFMT_MODULE=OFF -DCMAKE_CXX_SCAN_FOR_MODULES=OFF \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build /tmp/apt_batch_build
# The build does not auto-install. Copy the built local.apt-batch-exporter.geode
# into the test copy's geode/mods/ (never the Steam install), and remove it and
# any geode/unzipped copy after the export run. The mod does nothing unless
# APT_BATCH_QUEUE is set (the runner sets it).

# 3. Ensure Steam is running (e.g. `steam -silent`), then export in batches.
flock "$S/gd.lock" taskset -c 0-3,6-9 \
  python3 "$T/run_batch_export.py" --sisyphus-dir "$S" \
  --gd-dir /path/to/GD_2.2091 --compatdata /path/to/.test_env/compatdata \
  --max-per-run 30 --max-launches 100

# 4. Publish exports into the level directory and list unswept IDs.
python3 "$T/link_exports.py" --sisyphus-dir "$S" --ids-out /tmp/unswept_ids.txt

# 5. Sweep + verify routes (respect the 4-thread / 4GB machine budget).
python3 "$T/sweep_routes.py" --sisyphus-dir "$S" \
  --bin "$S/bin/apsim_baseline" --ids-file /tmp/unswept_ids.txt \
  --out "$S/work/export/sweep.json" \
  --workers 4 --threads 1 --big-workers 1 --big-threads 4 \
  --beam 200 --time 20
```

## Notes

- `run_batch_export.py` passes `APT_BATCH_QUEUE/LOG/CURRENT/MAX` env vars to the
  mod; paths are converted to Wine `Z:\...` paths.
- Keep only one GD instance running; wrap launches in the shared `gd.lock`.
- `sweep_routes.py` defaults `--routes-dir` to `<sisyphus>/routes` and never
  overwrites a route that already exists.

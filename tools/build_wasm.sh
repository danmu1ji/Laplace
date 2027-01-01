#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
EMSDK_ENV="${EMSDK_ENV:-/home/admin/Documents/proj/Laplace/.test_env/emsdk/emsdk_env.sh}"
if ! command -v em++ >/dev/null 2>&1; then
  # shellcheck disable=SC1090
  source "$EMSDK_ENV" >/dev/null 2>&1
fi

OUT_DIR="$ROOT/build-wasm"
OBJ_DIR="$OUT_DIR/obj"
mkdir -p "$OBJ_DIR"

# No AP_SIM_LIBCXX: the macros on the site are mostly recorded on Windows, so the simulator keeps the order of the Windows build.
CXXFLAGS=(
  -std=c++23
  -O2
  -ffp-contract=off
  -fno-fast-math
  -fno-exceptions
)

SIM_SRCS=(
  sim/collision.cpp
  sim/collision2.cpp
  sim/physics.cpp
  sim/step.cpp
  sim/swift.cpp
  sim/enter_effects.cpp
  sim/rotation.cpp
  sim/slopes.cpp
  sim/world.cpp
  sim/timeline.cpp
  sim/camera.cpp
  sim/triggers.cpp
  sim/triggers_analyze.cpp
  sim/triggers_area.cpp
  sim/triggers_blocks.cpp
  sim/triggers_commands.cpp
  sim/triggers_fire.cpp
  sim/triggers_follow.cpp
  sim/triggers_groups.cpp
  sim/triggers_items.cpp
  sim/triggers_move.cpp
  sim/triggers_positions.cpp
  sim/triggers_state.cpp
)

OBJS=()
PIDS=()
# an old object built against an older header has other struct layouts
NEWEST_HEADER="$(ls -t "$ROOT"/sim/*.hpp | head -1)"
for src in "${SIM_SRCS[@]}"; do
  base="$(basename "$src" .cpp)"
  obj="$OBJ_DIR/$base.o"
  OBJS+=("$obj")
  if [ ! -f "$obj" ] || [ "$ROOT/$src" -nt "$obj" ] || [ "$NEWEST_HEADER" -nt "$obj" ]; then
    em++ "${CXXFLAGS[@]}" -c "$ROOT/$src" -o "$obj" &
    PIDS+=($!)
  fi
done

em++ "${CXXFLAGS[@]}" -c "$ROOT/tools/wasm_preview.cpp" -o "$OBJ_DIR/wasm_preview.o" &
PIDS+=($!)
OBJS+=("$OBJ_DIR/wasm_preview.o")

for pid in "${PIDS[@]}"; do
  wait "$pid"
done

em++ -O2 \
  "${OBJS[@]}" \
  -o "$OUT_DIR/laplace_preview_core.mjs" \
  -sMODULARIZE=1 \
  -sEXPORT_ES6=1 \
  -sEXPORT_NAME=_createLaplaceWasm \
  -sENVIRONMENT=web,worker,node \
  -sDYNAMIC_EXECUTION=0 \
  -sALLOW_MEMORY_GROWTH=1 \
  -sINITIAL_MEMORY=33554432 \
  -sMAXIMUM_MEMORY=1073741824 \
  -sSTACK_SIZE=2097152 \
  -sEXPORTED_RUNTIME_METHODS='["HEAPU8"]' \
  -sEXPORTED_FUNCTIONS='["_malloc","_free","_lp_create","_lp_destroy","_lp_load_level","_lp_load_macro","_lp_set_options","_lp_render_at","_lp_frame_ptr","_lp_frame_size","_lp_state_json"]'

mv "$OUT_DIR/laplace_preview_core.wasm" "$OUT_DIR/laplace_preview.wasm"

python3 - "$OUT_DIR/laplace_preview_core.mjs" "$ROOT/tools/wasm_preview_api.mjs" "$OUT_DIR/laplace_preview.js" <<'PY'
import sys
core_path, api_path, out_path = sys.argv[1:4]
core = open(core_path, "r", encoding="utf-8").read()
# Replace core wasm filename default and remove default export so wrapper cleanly exports init(wasmUrl)
core = core.replace("laplace_preview_core.wasm", "laplace_preview.wasm")
core = core.replace("export default _createLaplaceWasm;", "")
api = open(api_path, "r", encoding="utf-8").read()
with open(out_path, "w", encoding="utf-8") as f:
    f.write(core)
    f.write("\n\n")
    f.write(api)
PY

rm -f "$OUT_DIR/laplace_preview_core.mjs"
ls -lh "$OUT_DIR/laplace_preview.js" "$OUT_DIR/laplace_preview.wasm"
gzip -c "$OUT_DIR/laplace_preview.wasm" | wc -c | awk '{printf "laplace_preview.wasm gzipped: %.1f KB (%d bytes)\n", $1/1024, $1}'

// ES module wrapper appended to Emscripten's laplace_preview core.
// Exports: init(wasmUrl) -> Promise<PreviewInstance>
// Strict CSP safe (no eval / new Function), Web Worker + Browser + Node compatible.

const _encoder = new TextEncoder();
const _decoder = new TextDecoder("utf-8");

function _readCStr(mod, ptr) {
  if (!ptr) return "";
  const heap = mod.HEAPU8;
  let end = ptr;
  while (heap[end] !== 0) end++;
  return _decoder.decode(heap.subarray(ptr, end));
}

function _allocUtf8(mod, str) {
  const bytes = _encoder.encode(str);
  const ptr = mod._malloc(bytes.length + 1);
  if (!ptr) throw new Error("WASM out of memory");
  mod.HEAPU8.set(bytes, ptr);
  mod.HEAPU8[ptr + bytes.length] = 0;
  return { ptr, len: bytes.length };
}

function _optBool(val) {
  if (val === undefined || val === null) return -1;
  return val ? 1 : 0;
}

export async function init(wasmUrl) {
  const resolvedUrl = wasmUrl ? String(wasmUrl) : undefined;
  const mod = await _createLaplaceWasm({
    locateFile(path) {
      if (path.endsWith(".wasm") && resolvedUrl) return resolvedUrl;
      return path;
    },
  });

  let handle = mod._lp_create();
  if (!handle) {
    throw new Error("Failed to initialize Laplace preview session");
  }

  return {
    loadLevel(k4String, meta) {
      if (!handle) return { ok: false, error: "Preview instance is disposed", objectCount: 0, unsupportedObjects: 0 };
      if (typeof k4String !== "string" || k4String.length === 0) {
        return { ok: false, error: "k4String must be a non-empty string", objectCount: 0, unsupportedObjects: 0 };
      }
      let metaStr = "";
      if (typeof meta === "string") {
        metaStr = meta;
      } else if (meta && typeof meta === "object") {
        try {
          metaStr = JSON.stringify(meta);
        } catch (e) {
          return { ok: false, error: "Invalid meta object", objectCount: 0, unsupportedObjects: 0 };
        }
      }
      let k4Buf = null;
      let metaBuf = null;
      try {
        k4Buf = _allocUtf8(mod, k4String);
        metaBuf = _allocUtf8(mod, metaStr);
        const resPtr = mod._lp_load_level(handle, k4Buf.ptr, k4Buf.len, metaBuf.ptr, metaBuf.len);
        return JSON.parse(_readCStr(mod, resPtr));
      } catch (e) {
        return { ok: false, error: String(e && e.message ? e.message : e), objectCount: 0, unsupportedObjects: 0 };
      } finally {
        if (k4Buf) mod._free(k4Buf.ptr);
        if (metaBuf) mod._free(metaBuf.ptr);
      }
    },

    // macro: { framerate, inputs, seed?, seedMode?, frameOffset?, routeP2ToP1? }
    // seed: random seed the macro was recorded with. seedMode: "tick" (default, set every tick) or "reset" (set once per attempt).
    // frameOffset: frames added to every input. Left out, a macro that dies is also tried at -1 and +1 (see frameOffset in the result).
    // routeP2ToP1: default false. true: player 2's inputs go to player 1 when two player mode is off or there is no second player.
    loadMacro(macro) {
      if (!handle) return { ok: false, error: "Preview instance is disposed", totalTicks: 0, totalSeconds: 0 };
      if (!macro || typeof macro !== "object") {
        return { ok: false, error: "macro must be an object", totalTicks: 0, totalSeconds: 0 };
      }
      const framerate = Number(macro.framerate);
      if (!Number.isFinite(framerate) || framerate < 1 || framerate > 100000) {
        return { ok: false, error: "Invalid macro framerate", totalTicks: 0, totalSeconds: 0 };
      }
      const inputs = Array.isArray(macro.inputs) ? macro.inputs : null;
      if (!inputs) {
        return { ok: false, error: "macro.inputs must be an array", totalTicks: 0, totalSeconds: 0 };
      }
      const count = inputs.length;
      const offset = Number.isInteger(macro.frameOffset) ? macro.frameOffset : -2147483648;
      const hasSeed = Number.isInteger(macro.seed);
      const seedMode = !hasSeed ? 0 : macro.seedMode === "reset" ? 1 : 2;
      let fPtr = 0, pPtr = 0, bPtr = 0, dPtr = 0;
      try {
        if (count > 0) {
          fPtr = mod._malloc(count * 4);
          pPtr = mod._malloc(count);
          bPtr = mod._malloc(count);
          dPtr = mod._malloc(count);
          if (!fPtr || !pPtr || !bPtr || !dPtr) {
            return { ok: false, error: "WASM out of memory allocating macro inputs", totalTicks: 0, totalSeconds: 0 };
          }
          const fView = new Int32Array(mod.HEAPU8.buffer, fPtr, count);
          const pView = new Uint8Array(mod.HEAPU8.buffer, pPtr, count);
          const bView = new Uint8Array(mod.HEAPU8.buffer, bPtr, count);
          const dView = new Uint8Array(mod.HEAPU8.buffer, dPtr, count);
          for (let i = 0; i < count; i++) {
            const ev = inputs[i];
            fView[i] = (ev && Number.isFinite(ev.frame)) ? (ev.frame | 0) : 0;
            pView[i] = (ev && ev.player === 2) ? 2 : 1;
            bView[i] = (ev && Number.isFinite(ev.button)) ? (ev.button & 0xff) : 1;
            dView[i] = (ev && ev.down) ? 1 : 0;
          }
        }
        const resPtr = mod._lp_load_macro(handle, framerate, fPtr, pPtr, bPtr, dPtr, count, offset, hasSeed ? macro.seed >>> 0 : 0, seedMode, macro.routeP2ToP1 === true ? 1 : 0);
        return JSON.parse(_readCStr(mod, resPtr));
      } catch (e) {
        return { ok: false, error: String(e && e.message ? e.message : e), totalTicks: 0, totalSeconds: 0 };
      } finally {
        if (fPtr) mod._free(fPtr);
        if (pPtr) mod._free(pPtr);
        if (bPtr) mod._free(bPtr);
        if (dPtr) mod._free(dPtr);
      }
    },

    setOptions(opts) {
      if (!handle || !opts || typeof opts !== "object") return;
      const width = Number.isFinite(opts.width) ? (opts.width | 0) : 0;
      const height = Number.isFinite(opts.height) ? (opts.height | 0) : 0;
      const thick = Number.isFinite(opts.playerHitboxThickness) ? Number(opts.playerHitboxThickness) : -1;
      const trailSec = Number.isFinite(opts.trailIntervalSeconds) ? Number(opts.trailIntervalSeconds) : Number.NaN;
      mod._lp_set_options(
        handle,
        width,
        height,
        thick,
        trailSec,
        _optBool(opts.showHud),
        _optBool(opts.showHitboxes),
        _optBool(opts.showObjects),
        _optBool(opts.showTrail),
        _optBool(opts.showInputs),
        _optBool(opts.hitboxTrail)
      );
    },

    renderAt(seconds) {
      if (!handle) return false;
      const t = Number.isFinite(seconds) ? Number(seconds) : 0;
      return mod._lp_render_at(handle, t) !== 0;
    },

    frameBuffer() {
      if (!handle) return new Uint8ClampedArray(0);
      const ptr = mod._lp_frame_ptr(handle);
      const size = mod._lp_frame_size(handle);
      if (!ptr || size <= 0) return new Uint8ClampedArray(0);
      return new Uint8ClampedArray(mod.HEAPU8.buffer, ptr, size);
    },

    state() {
      if (!handle) {
        return { time: 0, duration: 0, progress: 0, dead: false, finished: false, unsupportedObjects: 0 };
      }
      const ptr = mod._lp_state_json(handle);
      return JSON.parse(_readCStr(mod, ptr));
    },

    dispose() {
      if (!handle) return;
      mod._lp_destroy(handle);
      handle = 0;
    },
  };
}

#!/usr/bin/env python3
"""Resumable real-GD 2.2091 batch exporter runner.

Requires the local Geode mod local.apt-batch-exporter installed in GD's
geode/mods directory and the Steam client running (the game exits immediately
without Steam). Reads work/download_status.json + pinned lists, launches real
Geometry Dash under Proton, and writes exported JSONL files into work/exported.
"""
import argparse, json, os, subprocess, sys, time
from pathlib import Path

PROJECT_ROOT = Path(__file__).resolve().parents[3]
DEFAULT_SISYPHUS = PROJECT_ROOT / "sisyphus"
PROTON = ""
WINESERVER = ""
GD_DIR = ""
GD_EXE = ""
COMPATDATA = ""
STEAM_ROOT = ""
MOD_FILE = ""


def win_path(p):
    return "Z:" + str(Path(p).resolve()).replace("/", "\\")


def steam_running():
    uid = os.getuid()
    try:
        p = subprocess.run(["pgrep", "-u", str(uid), "-x", "steam"], capture_output=True, text=True, timeout=5)
        if p.returncode == 0 and p.stdout.strip():
            return True
    except Exception:
        pass
    pid_file = Path.home() / ".steam" / "steam.pid"
    if pid_file.exists():
        try:
            pid = int(pid_file.read_text().strip())
            os.kill(pid, 0)
            return True
        except Exception:
            pass
    return False


def kill_gd_wine():
    env = os.environ.copy()
    env["WINEPREFIX"] = f"{COMPATDATA}/pfx"
    try:
        subprocess.run([WINESERVER, "-k"], env=env, timeout=10, capture_output=True)
    except Exception:
        pass
    time.sleep(1.0)


def refuse_steam_paths(paths, steam_root):
    """The exporter must only run against a test copy with its own prefix."""
    for p in paths:
        real = Path(p).resolve()
        if real.is_relative_to(steam_root) or "steamapps" in (part.lower() for part in real.parts):
            sys.exit(f"[ABORT] refusing to use a path inside a Steam install/library: {real}")


def check_geode_mod_installed():
    if not Path(MOD_FILE).exists():
        raise FileNotFoundError(f"Temp mod not installed: {MOD_FILE}")


def read_done_skipped(log_path, out_dir):
    done, skipped = set(), {}
    if log_path.exists():
        for line in log_path.read_text(errors="replace").splitlines():
            try:
                rec = json.loads(line)
            except Exception:
                continue
            if rec.get("ev") != "level":
                continue
            lid = int(rec.get("level_id", 0))
            st = rec.get("status")
            if st == "ok":
                p = out_dir / f"{rec.get('tag', lid)}.objects.jsonl"
                if p.exists() and p.stat().st_size > 64:
                    done.add(lid)
            elif st in ("crash", "timeout", "error"):
                skipped[lid] = rec
    for p in out_dir.glob("*.objects.jsonl"):
        tok = p.name.split(".", 1)[0]
        if p.stat().st_size > 64 and tok.isdigit():
            done.add(int(tok))
    return done, skipped


def build_queue(done, skipped, out_dir, lists_dir, status_path):
    ds = json.loads(status_path.read_text())
    items = []
    entries = []
    for fn in ("aredl_top500.json", "ill_top500_22.json"):
        for x in json.loads((lists_dir / fn).read_text()):
            if x.get("level_id"):
                entries.append(x)
    seen = set()
    for u in entries:
        lid = int(u["level_id"])
        if lid in seen or lid in done or lid in skipped:
            continue
        seen.add(lid)
        meta = ds.get(str(lid))
        if not meta or meta.get("status") != "ok":
            continue
        raw_path = Path(meta["raw_path"])
        if not raw_path.exists() or raw_path.stat().st_size == 0:
            continue
        items.append({
            "level_id": lid, "name": meta.get("name") or u.get("name") or "level",
            "raw_path": win_path(raw_path), "out_dir": win_path(out_dir), "tag": str(lid),
            "game_version": int(meta["game_version"]) if meta.get("game_version") is not None else 0,
            "two_player": bool(meta.get("two_player", False)),
            "length_code": int(meta["length_code"]) if meta.get("length_code") is not None else 0,
            "approx_objects": int(meta["approx_objects"]) if meta.get("approx_objects") is not None else 0,
            "level_version": int(meta["level_version"]) if meta.get("level_version") is not None else 1,
            "song_id": int(meta["song_id"]) if meta.get("song_id") is not None else 0,
            "audio_track": int(meta["audio_track"]) if meta.get("audio_track") is not None else 0,
            "coins": int(meta["coins"]) if meta.get("coins") is not None else 0,
            "stars": int(meta["stars"]) if meta.get("stars") is not None else 0,
            "demon": int(meta["demon"]) if meta.get("demon") is not None else 0,
        })
    return items


def append_log(log_path, obj):
    with log_path.open("a") as f:
        f.write(json.dumps(obj) + "\n")
        f.flush()


def parse_args():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--sisyphus-dir", default=str(DEFAULT_SISYPHUS))
    ap.add_argument("--work-dir", default="", help="default: <sisyphus>/work/export")
    ap.add_argument("--gd-dir", default=str(PROJECT_ROOT / "GD_2.2091"))
    ap.add_argument("--gd-exe", default="", help="default: <gd-dir>/GeometryDash.exe")
    ap.add_argument("--compatdata", default=str(PROJECT_ROOT / ".test_env" / "compatdata"))
    ap.add_argument("--steam-root", default=str(Path.home() / ".local/share/Steam"))
    ap.add_argument("--proton", default="", help="default: <steam-root>/steamapps/common/Proton - Experimental/proton")
    ap.add_argument("--wineserver", default="", help="default: next to proton under files/bin/wineserver")
    ap.add_argument("--mod-file", default="", help="default: <gd-dir>/geode/mods/local.apt-batch-exporter.geode")
    ap.add_argument("--max-per-run", type=int, default=30)
    ap.add_argument("--level-timeout", type=float, default=90.0)
    ap.add_argument("--boot-timeout", type=float, default=45.0)
    ap.add_argument("--max-launches", type=int, default=100)
    ap.add_argument("--skip-steam-check", action="store_true")
    return ap.parse_args()


def main():
    global PROTON, WINESERVER, GD_DIR, GD_EXE, COMPATDATA, STEAM_ROOT, MOD_FILE
    args = parse_args()
    S = Path(args.sisyphus_dir).resolve()
    BASE = Path(args.work_dir).resolve() if args.work_dir else S / "work" / "export"
    BASE.mkdir(parents=True, exist_ok=True)
    GD_DIR = str(Path(args.gd_dir).resolve())
    GD_EXE = args.gd_exe or str(Path(GD_DIR) / "GeometryDash.exe")
    COMPATDATA = str(Path(args.compatdata).resolve())
    STEAM_ROOT = str(Path(args.steam_root).resolve())
    PROTON = args.proton or str(Path(STEAM_ROOT) / "steamapps/common/Proton - Experimental/proton")
    WINESERVER = args.wineserver or str(Path(PROTON).parent / "files/bin/wineserver")
    MOD_FILE = args.mod_file or str(Path(GD_DIR) / "geode/mods/local.apt-batch-exporter.geode")
    lists_dir = S / "lists"

    refuse_steam_paths((GD_DIR, GD_EXE, COMPATDATA, MOD_FILE), Path(STEAM_ROOT))
    check_geode_mod_installed()
    if not args.skip_steam_check and not steam_running():
        print("[ABORT] Steam client is not running. Start Steam first (e.g. `steam -silent`), "
              "otherwise Geometry Dash exits immediately with rc=1.", file=sys.stderr, flush=True)
        sys.exit(3)

    out_dir = BASE / "exported"
    out_dir.mkdir(parents=True, exist_ok=True)
    queue_path = BASE / "queue.jsonl"
    log_path = BASE / "export_log.jsonl"
    current_path = BASE / "current_level.json"
    gd_log_path = BASE / "gd_run.log"
    launch_num = 0
    while launch_num < args.max_launches:
        done, skipped = read_done_skipped(log_path, out_dir)
        pending = build_queue(done, skipped, out_dir, lists_dir, BASE / "download_status.json")
        if not pending:
            print(f"[DONE] done={len(done)} skipped={len(skipped)}", flush=True)
            break
        with queue_path.open("w") as f:
            for it in pending:
                f.write(json.dumps(it) + "\n")
        if current_path.exists():
            current_path.unlink()
        launch_num += 1
        print(f"\n[LAUNCH {launch_num}/{args.max_launches}] pending={len(pending)} done={len(done)} skipped={len(skipped)}", flush=True)
        env = os.environ.copy()
        env.update({
            "STEAM_COMPAT_DATA_PATH": COMPATDATA, "STEAM_COMPAT_CLIENT_INSTALL_PATH": STEAM_ROOT,
            "SteamAppId": "322170", "SteamGameId": "322170", "WINEDLLOVERRIDES": "xinput1_4=n,b",
            "APT_BATCH_QUEUE": win_path(queue_path), "APT_BATCH_LOG": win_path(log_path),
            "APT_BATCH_CURRENT": win_path(current_path), "APT_BATCH_MAX": str(args.max_per_run),
        })
        t_launch = time.monotonic()
        last_cur = None
        last_cur_time = t_launch
        seen_any_cur = False
        killed_reason = None
        start_log_size = log_path.stat().st_size if log_path.exists() else 0
        with gd_log_path.open("a") as gl:
            gl.write(f"\n=== LAUNCH {launch_num} @ {time.strftime('%Y-%m-%d %H:%M:%S')} ===\n")
            gl.flush()
            proc = subprocess.Popen([PROTON, "run", GD_EXE], cwd=GD_DIR, env=env, stdout=gl, stderr=subprocess.STDOUT)
            while proc.poll() is None:
                time.sleep(0.35)
                now = time.monotonic()
                if log_path.exists() and log_path.stat().st_size > start_log_size:
                    try:
                        with log_path.open("r", errors="replace") as lf:
                            lf.seek(start_log_size)
                            tail_txt = lf.read()
                        if '"ev":"batch_done"' in tail_txt or '"ev": "batch_done"' in tail_txt:
                            time.sleep(0.5)
                            killed_reason = "batch_done_clean"
                            break
                    except Exception:
                        pass
                cur = None
                if current_path.exists():
                    try:
                        cur = json.loads(current_path.read_text())
                    except Exception:
                        cur = None
                if cur != last_cur:
                    last_cur = cur
                    last_cur_time = now
                    if cur is not None:
                        seen_any_cur = True
                        print(f"  -> exporting {cur.get('name')} ({cur.get('level_id')})", flush=True)
                if cur is None and not seen_any_cur and (now - t_launch) > args.boot_timeout:
                    killed_reason = f"boot_timeout_{args.boot_timeout}s"
                    break
                if cur is not None and (now - last_cur_time) > args.level_timeout:
                    killed_reason = f"level_timeout_{args.level_timeout}s"
                    break
                if cur is None and seen_any_cur and (now - last_cur_time) > 25.0:
                    killed_reason = "stall_between_levels"
                    break
            if killed_reason == "batch_done_clean":
                print(f"  [DONE] batch_done received ({time.monotonic()-t_launch:.1f}s)", flush=True)
                try:
                    proc.terminate()
                    proc.wait(timeout=3)
                except Exception:
                    pass
                kill_gd_wine()
            elif killed_reason:
                print(f"  [KILL] {killed_reason} (last_cur={last_cur})", flush=True)
                try:
                    proc.terminate()
                    proc.wait(timeout=5)
                except Exception:
                    pass
                kill_gd_wine()
                if last_cur and last_cur.get("level_id"):
                    append_log(log_path, {"ev": "level", "level_id": int(last_cur["level_id"]),
                        "tag": last_cur.get("tag", str(last_cur["level_id"])), "name": last_cur.get("name", ""),
                        "status": "timeout", "error": killed_reason})
                if current_path.exists():
                    current_path.unlink()
            else:
                rc = proc.returncode
                print(f"  [EXIT] rc={rc} elapsed={time.monotonic()-t_launch:.1f}s", flush=True)
                if current_path.exists():
                    try:
                        c = json.loads(current_path.read_text())
                    except Exception:
                        c = None
                    if c and c.get("level_id"):
                        print(f"  [CRASH] {c.get('name')} ({c.get('level_id')}) rc={rc}", flush=True)
                        append_log(log_path, {"ev": "level", "level_id": int(c["level_id"]),
                            "tag": c.get("tag", str(c["level_id"])), "name": c.get("name", ""),
                            "status": "crash", "error": f"gd_exit_rc={rc}"})
                    current_path.unlink()
                kill_gd_wine()
                if killed_reason is None and rc != 0 and not seen_any_cur:
                    print("[ABORT] GD failed before loading any level! Check gd_run.log and Geode logs.", flush=True)
                    sys.exit(3)
        time.sleep(1.0)

    done, skipped = read_done_skipped(log_path, out_dir)
    latest = {}
    if log_path.exists():
        for line in log_path.read_text(errors="replace").splitlines():
            try:
                rec = json.loads(line)
            except Exception:
                continue
            if rec.get("ev") == "level":
                latest[str(rec["level_id"])] = rec
    (BASE / "export_index.json").write_text(json.dumps({"done_count": len(done), "skipped_count": len(skipped), "records": latest}, indent=2))
    print(f"[SUMMARY] done={len(done)} skipped={len(skipped)}", flush=True)


if __name__ == "__main__":
    main()

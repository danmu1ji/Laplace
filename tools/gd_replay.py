#!/usr/bin/env python3
"""Replay Laplace routes in real Geometry Dash 2.2091 under Proton and report dead/complete.

Requires the local.apt-replay Geode mod installed in GD_2.2091/geode/mods.
Holds sisyphus/gd.lock exclusively for the whole GD run (use --no-lock only if already wrapped in flock).

Examples:
  taskset -c 0-3,6-9 python3 gd_replay.py --routes-dir /home/admin/Documents/proj/Laplace/sisyphus/routes --limit 5
  taskset -c 0-3,6-9 python3 gd_replay.py /home/admin/Documents/proj/Laplace/sisyphus/routes/102243781.gdr.json
"""
import argparse
import fcntl
import json
import os
import re
import subprocess
import sys
import time
from collections import OrderedDict, defaultdict
from pathlib import Path

ROOT = Path(os.environ.get("APT_ROOT", "/home/admin/Documents/proj/Laplace"))
S = Path(os.environ.get("APT_SISYPHUS", str(ROOT / "sisyphus")))
BASE = Path(os.environ.get("APT_CORPUS", str(ROOT / ".test_env/corpus_top300")))
PROTON = os.environ.get(
    "APT_PROTON", "/home/admin/.local/share/Steam/steamapps/common/Proton - Experimental/proton")
WINESERVER = os.environ.get(
    "APT_WINESERVER", "/home/admin/.local/share/Steam/steamapps/common/Proton - Experimental/files/bin/wineserver")
GD_DIR = Path(os.environ.get("APT_GD_DIR", str(ROOT / "GD_2.2091")))
GD_EXE = str(GD_DIR / "GeometryDash.exe")
COMPATDATA = os.environ.get("APT_COMPATDATA", str(ROOT / ".test_env/compatdata"))
STEAM_ROOT = "/home/admin/.local/share/Steam"
STEAM_SH = f"{STEAM_ROOT}/steam.sh"
STEAM_PIDFILE = Path("/home/admin/.steam/steam.pid")
STEAM_CONNLOG = Path(STEAM_ROOT) / "logs/connection_log.txt"
MOD_PATH = GD_DIR / "geode/mods/local.apt-replay.geode"
# Verdicts must come from the game plus the replay mod only. Everything else is hidden
# for the run: our own mod hooks destroyPlayer/levelComplete, the exporter exits the game.
ALLOWED_MODS = {"local.apt-replay.geode", "geode.node-ids.geode"}
HIDDEN_SUFFIX = ".replay-hidden"


def restore_mods():
    for p in (GD_DIR / "geode/mods").glob(f"*.geode{HIDDEN_SUFFIX}"):
        os.replace(p, p.with_name(p.name[: -len(HIDDEN_SUFFIX)]))


def hide_other_mods():
    restore_mods()  # left over from a killed run
    for p in (GD_DIR / "geode/mods").glob("*.geode"):
        if p.name not in ALLOWED_MODS:
            os.replace(p, p.with_name(p.name + HIDDEN_SUFFIX))


def win_path(p: Path) -> str:
    return "Z:" + str(Path(p).resolve()).replace("/", "\\")


def kill_gd_wine():
    env = os.environ.copy()
    env["WINEPREFIX"] = f"{COMPATDATA}/pfx"
    try:
        subprocess.run([WINESERVER, "-k"], env=env, timeout=10, capture_output=True)
    except Exception:
        pass
    time.sleep(0.5)


def steam_alive():
    try:
        pid = int(STEAM_PIDFILE.read_text().strip())
        cmd = Path(f"/proc/{pid}/cmdline").read_bytes().replace(b"\0", b" ")
        return b"steam" in cmd
    except Exception:
        return False


def ensure_steam(timeout=45.0):
    """GD 2.2091 exits 1 when the Steam client is not running; start it headless."""
    if steam_alive():
        return
    offset = STEAM_CONNLOG.stat().st_size if STEAM_CONNLOG.exists() else 0
    print("[replay] Steam client not running; starting steam.sh -silent", file=sys.stderr)
    subprocess.Popen([STEAM_SH, "-silent"], stdout=subprocess.DEVNULL,
                     stderr=subprocess.DEVNULL, start_new_session=True)
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if steam_alive() and STEAM_CONNLOG.exists():
            try:
                with STEAM_CONNLOG.open(errors="replace") as f:
                    f.seek(offset)
                    if "Logged On" in f.read():
                        return
            except Exception:
                pass
        time.sleep(0.5)
    raise RuntimeError("Steam client did not become ready (needed by GD 2.2091)")


def seq_bits(g):
    """Return (p1_bits, p2_bits, swifts): one char per tick, and [tick, inputs] for the ticks with several inputs of a
    player, in order ("1h1r": player 1 holds then releases)."""
    ev = defaultdict(list)
    for t in g.get("inputs", []):
        ev[int(t["frame"])].append(t)
    b = 0
    p1 = []
    p2 = []
    sw = []
    for i in range(int(g["ticks"])):
        here = [bool(t.get("2p")) for t in ev.get(i, [])]
        if max(here.count(True), here.count(False)) > 1:
            sw.append([i, "".join(("2" if t.get("2p") else "1") + ("h" if t.get("down") else "r") for t in ev[i])])
        for t in ev.get(i, []):
            bit = 2 if t.get("2p") else 1
            if t.get("down"):
                b |= bit
            else:
                b &= ~bit
        p1.append("1" if (b & 1) else "0")
        p2.append("1" if (b & 2) else "0")
    return "".join(p1), "".join(p2), sw


def load_route(path: Path):
    raw = path.read_text()
    if path.name.endswith(".gdr.json"):
        g = json.loads(raw)
        lid = int(g.get("level", {}).get("id", 0))
        if not lid:
            stem = path.name.split(".")[0].split("@")[0]
            lid = int(stem)
        tps = float(g.get("framerate", 240.0))
        ticks = int(g.get("ticks", 0))
        p1, p2, sw = seq_bits(g)
        name = g.get("level", {}).get("name") or "level"
        has_setup = "setup" in g or Path(f"{path}.setup").exists()
        return dict(file=str(path), level_id=lid, name=name, tps=tps, ticks=ticks,
                    p1=p1, p2=p2, sw=sw, has_setup=has_setup, two_player=False)
    # plain text route: one char per tick, TPS from <id>@<tps>.txt
    m = re.match(r"(\d+)(?:@(\d+(?:\.\d+)?))?(?=\.|$)", path.name)
    lid_s, tps = m[1], float(m[2] or 240)
    lid = int(lid_s)
    # one digit (0-3) a tick; a swift before it, {hrh} or {hrh,hr}, lists the inputs inside that tick
    digits, sw = [], []
    for body, d in re.findall(r"(?:\{([hr,]*)\})?([0-3])", raw):
        if body:
            a, _, c = body.partition(",")
            sw.append([len(digits), "".join("1" + x for x in a) + "".join("2" + x for x in c)])
        digits.append(int(d))
    p1 = "".join("01"[d & 1] for d in digits)
    p2 = "".join("01"[d >> 1] for d in digits)
    return dict(file=str(path), level_id=lid, name="level", tps=tps, ticks=len(p1),
                p1=p1, p2=p2, sw=sw, has_setup=Path(f"{path}.setup").exists(), two_player=False)


def collect_routes(args):
    files = []
    if args.routes:
        for f in args.routes:
            files.append(Path(f))
    if args.routes_dir:
        d = Path(args.routes_dir)
        for p in sorted(d.iterdir()):
            if p.name.endswith(".gdr.json") or (p.suffix == ".txt" and not p.name.endswith(".setup")):
                files.append(p)
    if args.ids:
        wanted = {int(x) for x in args.ids.split(",") if x.strip()}
        files = [p for p in files if int(p.name.split(".")[0].split("@")[0]) in wanted]
    routes = []
    seen = set()
    for p in files:
        rp = p.resolve()
        if str(rp) in seen:
            continue
        seen.add(str(rp))
        try:
            routes.append(load_route(p))
        except Exception as e:
            print(f"[warn] cannot parse {p}: {e}", file=sys.stderr)
    if args.limit:
        routes = routes[: args.limit]
    return routes


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("routes", nargs="*", help="route files (.gdr.json or .txt)")
    ap.add_argument("--routes-dir", default="")
    ap.add_argument("--ids", default="")
    ap.add_argument("--limit", type=int, default=0)
    ap.add_argument("--raw-dir", default=str(BASE / "raw"))
    ap.add_argument("--meta", default="", help="extra JSON {level_id: {game_version,two_player,name}} merged over download_status.json")
    ap.add_argument("--out", default="")
    ap.add_argument("--work-dir", default=str(S / "work/A6/replay_runs"))
    ap.add_argument("--timeout", type=float, default=900.0, help="overall GD run timeout in seconds")
    ap.add_argument("--stall-timeout", type=float, default=0.0, help="seconds without log growth before abort (0=off; long synchronous trials emit no tick lines)")
    ap.add_argument("--boot-timeout", type=float, default=40.0)
    ap.add_argument("--no-lock", action="store_true")
    ap.add_argument("--keep-files", action="store_true")
    ap.add_argument("--extra-ticks", type=int, default=0, help="allow this many extra idle ticks after the macro to reach the end wall")
    ap.add_argument("--log-from", type=int, default=-2)
    ap.add_argument("--log-to", type=int, default=-2)
    ap.add_argument("--log-last", type=int, default=0, help="log the last N ticks of each route")
    args = ap.parse_args()

    if "steamapps" in GD_DIR.resolve().parts:
        print(f"ERROR: refusing to run against a Steam install: {GD_DIR}", file=sys.stderr)
        return 2

    if not MOD_PATH.exists():
        print(f"ERROR: replay mod not installed: {MOD_PATH}", file=sys.stderr)
        return 2

    routes = collect_routes(args)
    if not args.routes and not args.routes_dir:
        args.routes_dir = str(S / "routes")
        routes = collect_routes(args)
    if not routes:
        print("no routes selected", file=sys.stderr)
        return 2

    meta = {}
    ds = BASE / "download_status.json"
    if ds.exists():
        try:
            meta = json.loads(ds.read_text())
        except Exception:
            meta = {}

    if args.meta and Path(args.meta).exists():
        try:
            meta.update({str(k): v for k, v in json.loads(Path(args.meta).read_text()).items()})
        except Exception as e:
            print(f"[warn] cannot read --meta {args.meta}: {e}", file=sys.stderr)
    raw_dir = Path(args.raw_dir)
    results = []
    runnable = []
    for r in routes:
        raw = raw_dir / f"{r['level_id']}.levelstring.txt"
        if r["has_setup"]:
            results.append({**{k: r[k] for k in ("file", "level_id", "name", "tps", "ticks")},
                            "status": "unsupported_setup"})
            continue
        if not raw.exists() or raw.stat().st_size == 0:
            results.append({**{k: r[k] for k in ("file", "level_id", "name", "tps", "ticks")},
                            "status": "missing_export", "raw_path": str(raw)})
            continue
        r["raw_path"] = str(raw)
        m = meta.get(str(r["level_id"]), {}) if isinstance(meta, dict) else {}
        r["game_version"] = int(m.get("game_version") or 22)
        r["two_player"] = bool(m.get("two_player", False))
        r["name"] = m.get("name") or r["name"]
        runnable.append(r)

    if not runnable:
        report = summarize(results, routes)
        emit(report, args)
        return 0

    work = Path(args.work_dir)
    work.mkdir(parents=True, exist_ok=True)
    run_tag = f'{time.strftime("%Y%m%d_%H%M%S")}_{os.getpid()}'
    # Results are matched by trial name, so two files with one basename must not share it.
    seen_names = defaultdict(int)
    for r in runnable:
        n = Path(r["file"]).name
        r["trial"] = f"{n}#{seen_names[n]}" if seen_names[n] else n
        seen_names[n] += 1
    queue_path = work / f"queue_{run_tag}.jsonl"
    log_path = work / f"replay_{run_tag}.jsonl"
    gd_log = work / f"gd_{run_tag}.log"
    if log_path.exists():
        log_path.unlink()

    # Group trials by level so each level string loads once.
    groups = OrderedDict()
    for r in runnable:
        key = (r["level_id"], r["two_player"], r["game_version"], r["raw_path"])
        groups.setdefault(key, []).append(r)

    with queue_path.open("w") as f:
        for (lid, two, gv, raw), items in groups.items():
            trials = []
            for r in items:
                trials.append({
                    "name": r["trial"],
                    "max_ticks": r["ticks"] + max(0, args.extra_ticks),
                    "tps": r["tps"],
                    "p1": r["p1"],
                    "p2": r["p2"],
                    "sw": r.get("sw", []),
                    "log_from": max(0, r["ticks"] - args.log_last) if args.log_last else args.log_from,
                    "log_to": r["ticks"] if args.log_last else args.log_to,
                })
            f.write(json.dumps({
                "level_id": lid,
                "name": items[0]["name"],
                "raw_path": win_path(Path(raw)),
                "game_version": gv,
                "two_player": two,
                "tps": items[0]["tps"],
                "trials": trials,
            }) + "\n")

    lock_f = None
    if not args.no_lock:
        lock_f = open(S / "gd.lock", "w")
        fcntl.flock(lock_f, fcntl.LOCK_EX)

    ensure_steam()

    env = os.environ.copy()
    env.update({
        "STEAM_COMPAT_DATA_PATH": COMPATDATA,
        "STEAM_COMPAT_CLIENT_INSTALL_PATH": STEAM_ROOT,
        "SteamAppId": "322170",
        "SteamGameId": "322170",
        "WINEDLLOVERRIDES": "xinput1_4=n,b",
        "APT_REPLAY_QUEUE": win_path(queue_path),
        "APT_REPLAY_LOG": win_path(log_path),
    })

    t0 = time.monotonic()
    last_size = 0
    last_growth = t0
    reason = None
    hide_other_mods()
    try:
        with gd_log.open("w") as gl:
            proc = subprocess.Popen([PROTON, "run", GD_EXE], cwd=str(GD_DIR), env=env,
                                    stdout=gl, stderr=subprocess.STDOUT)
            try:
                while True:
                    now = time.monotonic()
                    if proc.poll() is not None:
                        reason = f"gd_exit_{proc.returncode}"
                        break
                    size = log_path.stat().st_size if log_path.exists() else 0
                    if size > last_size:
                        last_size = size
                        last_growth = now
                        try:
                            txt = log_path.read_text(errors="replace")
                            if '"ev":"done"' in txt or '"ev": "done"' in txt:
                                time.sleep(0.3)
                                reason = "done"
                                break
                        except Exception:
                            pass
                    if now - t0 > args.timeout:
                        reason = "timeout"
                        break
                    if size == 0 and now - t0 > args.boot_timeout:
                        reason = "boot_timeout"
                        break
                    if args.stall_timeout > 0 and size > 0 and now - last_growth > args.stall_timeout:
                        reason = "stall_timeout"
                        break
                    time.sleep(0.2)
            finally:
                try:
                    proc.terminate()
                    proc.wait(timeout=3)
                except Exception:
                    pass
                kill_gd_wine()
    finally:
        restore_mods()

    # Parse log
    events = []
    if log_path.exists():
        for line in log_path.read_text(errors="replace").splitlines():
            line = line.strip()
            if not line:
                continue
            try:
                events.append(json.loads(line))
            except Exception:
                pass

    done_ev = next((e for e in events if e.get("ev") == "done"), None)
    conflict = bool(done_ev.get("conflict")) if done_ev else any("conflict" in str(e) for e in events if e.get("ev") == "error")
    trial_end = {e.get("trial"): e for e in events if e.get("ev") == "trial_end"}
    level_errors = {int(e.get("level_id", 0)): e for e in events if e.get("ev") == "error"}
    # tick lines for deaths/completion details if trial_end missing
    for r in runnable:
        ev = trial_end.get(r["trial"])
        base = {"file": r["file"], "level_id": r["level_id"], "name": r["name"],
                "tps": r["tps"], "requested_ticks": r["ticks"]}
        if ev is None:
            err = level_errors.get(r["level_id"])
            base.update({"status": "error" if err else "no_result",
                         "error": err.get("err") if err else None, "run_reason": reason})
        else:
            dead = int(ev.get("dead", 0))
            complete = int(ev.get("complete", 0))
            status = "complete" if (dead == 0 and complete == 1) else ("dead" if dead else "incomplete")
            if ev.get("tps_ok") is not True:  # wrong physics step, or a mod build too old to say
                status = "error"
                base["error"] = "tps_not_applied"
            base.update({
                "status": status,
                "ticks": ev.get("ticks"),
                "dead": dead,
                "complete": complete,
                "killerUid": ev.get("killerUid"),
                "killerId": ev.get("killerId"),
                "x": ev.get("x"),
                "y": ev.get("y"),
                "run_reason": reason,
            })
        results.append(base)

    report = summarize(results, routes)
    report["run"] = {"queue": str(queue_path), "log": str(log_path), "gd_log": str(gd_log),
                     "reason": reason, "elapsed_s": round(time.monotonic() - t0, 2),
                     "conflict": conflict, "done": done_ev}
    emit(report, args)
    if lock_f:
        fcntl.flock(lock_f, fcntl.LOCK_UN)
        lock_f.close()
    if not args.keep_files:
        pass  # keep by default for audit; user can delete work dir
    return 0 if report["summary"]["complete"] == len(routes) else 1


def summarize(results, routes):
    counts = defaultdict(int)
    for r in results:
        counts[r["status"]] += 1
    return {
        "summary": {"total": len(routes), "complete": counts.get("complete", 0),
                    "dead": counts.get("dead", 0), "incomplete": counts.get("incomplete", 0),
                    "error": counts.get("error", 0), "no_result": counts.get("no_result", 0),
                    "missing_export": counts.get("missing_export", 0),
                    "unsupported_setup": counts.get("unsupported_setup", 0)},
        "results": results,
    }


def emit(report, args):
    for r in report["results"]:
        st = r["status"]
        extra = ""
        if st == "dead":
            extra = f" tick={r.get('ticks')} uid={r.get('killerUid')} id={r.get('killerId')} x={r.get('x')}"
        elif st == "complete":
            extra = f" ticks={r.get('ticks')}/{r.get('requested_ticks')} x={r.get('x')}"
        elif st in ("incomplete", "no_result", "error"):
            extra = f" {r.get('error') or r.get('run_reason')}"
        print(f"[{st:18s}] {r['level_id']}@{r['tps']} {Path(r['file']).name}{extra}")
    s = report["summary"]
    print(f"SUMMARY total={s['total']} complete={s['complete']} dead={s['dead']} "
          f"incomplete={s['incomplete']} error={s['error']} no_result={s['no_result']} "
          f"missing_export={s['missing_export']} unsupported_setup={s['unsupported_setup']}")
    if args.out:
        Path(args.out).write_text(json.dumps(report, indent=1))
    else:
        # always write alongside the log for audit
        if report.get("run"):
            outp = Path(report["run"]["log"]).with_name(Path(report["run"]["log"]).stem + "_report.json")
            outp.write_text(json.dumps(report, indent=1))
            print(f"report: {outp}")


if __name__ == "__main__":
    sys.exit(main())

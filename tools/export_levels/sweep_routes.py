#!/usr/bin/env python3
"""Sweep new exports with apsim_baseline, verify each solve with replay, and save routes as <id>@<tps>.txt."""
import argparse, concurrent.futures, json, os, re, shutil, subprocess, time
from pathlib import Path

PROJECT_ROOT = Path(__file__).resolve().parents[3]
DEFAULT_SISYPHUS = PROJECT_ROOT / "sisyphus"
S = DEFAULT_SISYPHUS
LEVELS = S / "levels"
LISTS_DIR = S / "lists"
TASKSET = ["taskset", "-c", "0-3,6-9"]

RE_RESULT = re.compile(r"^result\s*:\s*(OK|FAILED)\s*\((.*)\)\s*;\s*(\d+)\s+ticks,\s*(\d+)\s+presses,\s*(\d+)\s+ticks simulated,\s*max layer\s*(\d+),.*?([\d.]+)\s*s")
RE_END = re.compile(r"^end of the macro\s*:\s*tick\s*(\d+)\s*dead=(\d+)\s*\(uid\s*(-?\d+)\)\s*complete=(\d+)\s*x=([-\d.]+)\s*y=([-\d.]+)")
RE_REPLAY = re.compile(r"^replay\s*:\s*dead=(\d+)\s*\(uid\s*(-?\d+)\)\s*complete=(\d+)\s*x=([-\d.]+)\s*y=([-\d.]+)\s*tick\s*(\d+)")
RE_LEVEL = re.compile(r"^level\s+(.*?)\s*:\s*(\d+)\s+objects,\s+length\s+([-\d.]+)\s+\(about\s+(-?\d+)\s+ticks\)")

def tpsfmt(t):
    t = float(t)
    return str(int(round(t))) if abs(t - round(t)) < 1e-9 else repr(t)

def load_tasks(ids_file):
    wanted = set(int(x.strip()) for x in Path(ids_file).read_text().splitlines() if x.strip())
    out = []
    seen = set()
    for fn, lname in (("aredl_top500.json", "aredl"), ("ill_top500_22.json", "ill")):
        for x in json.loads((LISTS_DIR / fn).read_text()):
            lid = x.get("level_id")
            if not lid or int(lid) not in wanted or int(lid) in seen: continue
            seen.add(int(lid))
            out.append({
                "list": lname,
                "rank": x.get("rank", x.get("n")),
                "level_id": int(lid),
                "name": x.get("name", ""),
                "tps": float(x["tps"]),
                "two_player": bool(x.get("two_player", False)),
            })
    return out

def run_one(task, binary, threads, beam, time_limit, routes_dir, macros_dir, subproc_extra):
    lid = task["level_id"]; tps = task["tps"]; tps_s = tpsfmt(tps)
    level_path = LEVELS / f"{lid}.objects.jsonl"
    macro = macros_dir / f"{lid}.txt"
    setup = macros_dir / f"{lid}.txt.setup"
    macro.unlink(missing_ok=True); setup.unlink(missing_ok=True)
    final_txt = routes_dir / f"{lid}@{tps_s}.txt"
    final_setup = routes_dir / f"{lid}@{tps_s}.txt.setup"
    rec = {**task, "solved": False, "replay_ok": False, "has_setup": False, "ticks": 0,
           "progress": None, "fail": None, "wall_s": 0.0, "replay_out": None, "route": None}
    if not level_path.exists():
        rec["fail"] = "no export"; return rec
    cmd = TASKSET + [str(binary), "solve", str(level_path), "--tps", tps_s, "--threads", str(threads),
                     "--beam", str(beam), "--time", str(time_limit), "--out", str(macro)]
    t0 = time.monotonic()
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, errors="replace", timeout=time_limit + subproc_extra)
        out, err, rc = p.stdout or "", p.stderr or "", p.returncode
    except subprocess.TimeoutExpired as e:
        rec["wall_s"] = round(time.monotonic() - t0, 2)
        rec["fail"] = f"subprocess_timeout_{time_limit + subproc_extra}s"
        macro.unlink(missing_ok=True); setup.unlink(missing_ok=True)
        return rec
    rec["wall_s"] = round(time.monotonic() - t0, 2)
    for line in out.splitlines():
        ls = line.strip()
        if m := RE_LEVEL.match(ls):
            rec["objects"] = int(m.group(2)); rec["length"] = float(m.group(3)); rec["est_ticks"] = int(m.group(4))
        elif m := RE_RESULT.match(ls):
            rec["solved"] = m.group(1) == "OK"
            rec["ticks"] = int(m.group(3)); rec["presses"] = int(m.group(4))
            rec["sim_ticks"] = int(m.group(5)); rec["max_layer"] = int(m.group(6))
            rec["solve_time"] = float(m.group(7))
            if not rec["solved"]: rec["fail"] = m.group(2)[:180]
        elif m := RE_REPLAY.match(ls):
            if rec["solved"]: rec["replay_inline"] = ls
    if rec.get("est_ticks"):
        rec["progress"] = round(100.0 * rec["ticks"] / rec["est_ticks"], 2)
    if rec["solved"] and macro.exists():
        if setup.exists(): rec["has_setup"] = True
        # standalone replay check
        rcmd = TASKSET + [str(binary), "replay", str(level_path), str(macro), "--tps", tps_s, "--from", "999999999"]
        try:
            rp = subprocess.run(rcmd, capture_output=True, text=True, errors="replace", timeout=900)
            r_out = (rp.stdout or "") + "\n" + (rp.stderr or "")
            ok = False
            for line in r_out.splitlines():
                ls = line.strip()
                if m := RE_END.match(ls):
                    rec["replay_out"] = ls
                    ok = rp.returncode == 0 and int(m.group(2)) == 0 and int(m.group(4)) == 1
                elif m := RE_REPLAY.match(ls):
                    if int(m.group(1)) == 0 and int(m.group(3)) == 1: ok = True
            rec["replay_ok"] = ok
            if ok:
                routes_dir.mkdir(parents=True, exist_ok=True)
                if not final_txt.exists():
                    shutil.move(str(macro), str(final_txt))
                    if setup.exists(): shutil.move(str(setup), str(final_setup))
                    rec["route"] = str(final_txt)
                else:
                    rec["fail"] = "route already exists"
            elif rec["fail"] is None:
                rec["fail"] = "replay_failed"
        except Exception as e:
            rec["fail"] = f"replay_error:{e}"
    else:
        if rec["fail"] is None:
            rec["fail"] = f"exit_{rc}_no_ok" if rc else "unknown"
    macro.unlink(missing_ok=True); setup.unlink(missing_ok=True)
    return rec

def summarize(rows):
    by = {}
    for l in ("aredl", "ill"):
        rr = [r for r in rows if r["list"] == l]
        by[l] = {"total": len(rr), "solved": sum(1 for r in rr if r["solved"]),
                 "replay_ok": sum(1 for r in rr if r["replay_ok"])}
    return by

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sisyphus-dir", default=str(DEFAULT_SISYPHUS))
    ap.add_argument("--bin", required=True)
    ap.add_argument("--ids-file", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--routes-dir", default="", help="default: <sisyphus>/routes")
    ap.add_argument("--macros-dir", default="", help="default: <sisyphus>/work/export/macros")
    ap.add_argument("--taskset", default="0-3,6-9", help="CPU list passed to taskset (empty disables)")
    ap.add_argument("--workers", type=int, default=4)
    ap.add_argument("--threads", type=int, default=1)
    ap.add_argument("--big-workers", type=int, default=1)
    ap.add_argument("--big-threads", type=int, default=4)
    ap.add_argument("--big-mb", type=float, default=80.0)
    ap.add_argument("--beam", type=int, default=200)
    ap.add_argument("--time", type=int, default=20)
    ap.add_argument("--subproc-extra", type=int, default=120)
    ap.add_argument("--merge-base", default="")
    ap.add_argument("--exclude-solved-base", action="store_true")
    args = ap.parse_args()
    global S, LEVELS, LISTS_DIR, TASKSET
    S = Path(args.sisyphus_dir).resolve()
    LEVELS = S / "levels"
    LISTS_DIR = S / "lists"
    TASKSET = ["taskset", "-c", args.taskset] if args.taskset else []
    routes_dir = Path(args.routes_dir).resolve() if args.routes_dir else S / "routes"
    routes_dir.mkdir(parents=True, exist_ok=True)
    macros_dir = Path(args.macros_dir).resolve() if args.macros_dir else S / "work/export/macros"
    macros_dir.mkdir(parents=True, exist_ok=True)
    tasks = load_tasks(args.ids_file)
    base_solved = {}
    if args.merge_base and Path(args.merge_base).exists():
        bd = json.loads(Path(args.merge_base).read_text())
        base_solved = {r["level_id"]: r for r in bd.get("results", [])}
        if args.exclude_solved_base:
            tasks = [t for t in tasks if not base_solved.get(t["level_id"], {}).get("replay_ok")]
    # skip tasks with existing route in routes_dir or S/routes
    def has_route(lid, tps):
        for d in (routes_dir, S / "routes"):
            for pat in (f"{lid}.gdr.json", f"{lid}@{tpsfmt(tps)}.txt", f"{lid}.txt"):
                if (d / pat).exists(): return True
        return False
    tasks = [t for t in tasks if not has_route(t["level_id"], t["tps"])]
    small, big = [], []
    for t in tasks:
        p = LEVELS / f"{t['level_id']}.objects.jsonl"
        sz = p.stat().st_size / (1024 * 1024) if p.exists() else 0
        (big if sz > args.big_mb else small).append(t)
    print(f"sweep: {len(tasks)} tasks ({len(small)} small w={args.workers} t={args.threads}, {len(big)} big w={args.big_workers} t={args.big_threads})", flush=True)
    results = []
    t0 = time.monotonic()
    def run_batch(batch, workers, threads):
        if not batch: return
        with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
            futs = [ex.submit(run_one, t, args.bin, threads, args.beam, args.time, routes_dir, macros_dir, args.subproc_extra) for t in batch]
            for fut in concurrent.futures.as_completed(futs):
                r = fut.result(); results.append(r)
                print(f"[{len(results):3d}/{len(tasks)}] {time.monotonic()-t0:6.1f}s {r['list']}#{r['rank']} {r['level_id']} {r['name'][:24]:24s} tps={r['tps']:g} {r['wall_s']:5.1f}s "
                      f"{r['progress'] if r['progress'] is not None else 0:5.1f}% {'OK' if r['replay_ok'] else 'FAIL'} {r['fail'] or ''}", flush=True)
    run_batch(small, args.workers, args.threads)
    run_batch(big, args.big_workers, args.big_threads)
    results.sort(key=lambda r: (0 if r["list"] == "aredl" else 1, r["rank"] if r["rank"] is not None else 0))
    if base_solved and args.merge_base:
        merged = dict(base_solved)
        for r in results: merged[r["level_id"]] = r
        results = sorted(merged.values(), key=lambda r: (0 if r["list"] == "aredl" else 1, r["rank"] if r.get("rank") is not None else 0))
    payload = {"generated_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
               "config": {k: getattr(args, k) for k in ("bin","workers","threads","big_workers","big_threads","beam","time","ids_file")},
               "summary": summarize(results), "wall_total_s": round(time.monotonic()-t0, 2), "results": results}
    Path(args.out).write_text(json.dumps(payload, indent=2))
    print(json.dumps(payload["summary"], indent=2), flush=True)
    print(f"wall={payload['wall_total_s']}s -> {args.out}", flush=True)

if __name__ == "__main__": main()

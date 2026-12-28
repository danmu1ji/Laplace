#!/usr/bin/env python3
"""Tick-level diff between a GD replay recording and a sim run.

Every "sim disagrees with GD" report should name the first tick where the two
diverge; that tick and the objects sitting in the player's box there are what
makes a report actionable. This prints both.

  # GD recording (work/<area>/runs/*.jsonl) vs a `apsim replay` run
  apsim replay L.objects.jsonl R.txt --tps 266 --to 200 > /tmp/sim.txt
  gd_sim_diff.py --rec work/review13/runs/replay_....jsonl --level 131112558 \
                 --sim /tmp/sim.txt

  # or let it run the sim for you
  gd_sim_diff.py --rec ....jsonl --level 131112558 \
                 --level-data sisyphus/levels/131112558.objects.jsonl \
                 --route sisyphus/routes/131112558@266.txt --apsim /tmp/apsim --tps 266
"""
import argparse
import json
import re
import subprocess
import sys

TICK_RE = re.compile(r"t=(\d+).*?\bx=(-?[\d.]+) y=(-?[\d.]+) yv=(-?[\d.]+)")
APSIM_TICK_RE = re.compile(r"t=(\d+) .*?\bx=(-?[\d.]+).*?\by=(-?[\d.]+)")


def gd_ticks(path, level_id):
    ticks = {}
    with open(path) as fh:
        for line in fh:
            line = line.strip()
            if not line or '"tick"' not in line:
                continue
            try:
                ev = json.loads(line)
            except json.JSONDecodeError:
                continue
            if ev.get("ev") != "tick":
                continue
            if level_id is not None and int(ev.get("level_id", 0)) != level_id:
                continue
            ticks[int(ev["t"])] = ev
    return ticks


def sim_ticks(text):
    ticks = {}
    for line in text.splitlines():
        m = APSIM_TICK_RE.match(line.strip())
        if m:
            ticks[int(m.group(1))] = (float(m.group(2)), float(m.group(3)))
            continue
        m = TICK_RE.search(line)
        if m:
            ticks[int(m.group(1))] = (float(m.group(2)), float(m.group(3)))
    return ticks


def run_sim(args):
    cmd = [args.apsim, "replay", args.level_data, args.route, "--tps", str(args.tps)]
    if args.to is not None:
        cmd += ["--to", str(args.to)]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode not in (0, 1):
        sys.exit("sim failed: %s\n%s" % (proc.returncode, proc.stderr[-2000:]))
    return proc.stdout


def boxes_at(objects_path, x, y, margin=1.0):
    """Objects whose rect overlaps the player box (30x30 at x,y, as GD builds it)."""
    hits = []
    with open(objects_path) as fh:
        for line in fh:
            line = line.strip()
            if not line or '"uid"' not in line:
                continue
            obj = json.loads(line)
            rect = obj.get("rect") or [0, 0, 0, 0]
            if (rect[0] - 30.0 - margin <= x <= rect[0] + rect[2] + margin
                    and rect[1] - 30.0 - margin <= y <= rect[1] + rect[3] + margin):
                hits.append(obj)
    return hits


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rec", required=True, help="GD recording jsonl")
    ap.add_argument("--level", type=int, help="level id to filter the recording by")
    ap.add_argument("--sim", help="file with a captured `apsim replay` run")
    ap.add_argument("--apsim", help="apsim binary to run instead of --sim")
    ap.add_argument("--level-data", help="<id>.objects.jsonl, needed with --apsim")
    ap.add_argument("--route", help="macro file, needed with --apsim")
    ap.add_argument("--tps", type=float, default=240.0)
    ap.add_argument("--to", type=int)
    ap.add_argument("--tol", type=float, default=0.01, help="px tolerance")
    ap.add_argument("--context", type=int, default=6, help="ticks printed around the divergence")
    args = ap.parse_args()

    if args.apsim:
        if not (args.level_data and args.route):
            sys.exit("--apsim needs --level-data and --route")
        text = run_sim(args)
    elif args.sim:
        text = open(args.sim).read()
    else:
        sys.exit("pass --sim <file> or --apsim <binary>")

    gd = gd_ticks(args.rec, args.level)
    sim = sim_ticks(text)
    if not gd:
        sys.exit("no ticks for level %s in %s" % (args.level, args.rec))
    if not sim:
        sys.exit("no ticks parsed from the sim output")

    first = None
    for t in sorted(gd):
        s = sim.get(t)
        if s is None:
            first = (t, None)
            break
        dx = abs(s[0] - float(gd[t]["x"]))
        dy = abs(s[1] - float(gd[t]["y"]))
        if max(dx, dy) > args.tol:
            first = (t, (dx, dy))
            break

    print("gd ticks: %d (t=%d..%d) | sim ticks: %d (t=%d..%d)"
          % (len(gd), min(gd), max(gd), len(sim), min(sim), max(sim)))
    if first is None:
        print("no divergence within %.3f px over the common ticks" % args.tol)
        return 0

    t0, delta = first
    if delta is None:
        print("first divergence: t=%d — sim has no tick there (run ended early)" % t0)
    else:
        print("first divergence: t=%d (dx=%.3f dy=%.3f)" % (t0, delta[0], delta[1]))
    lo, hi = max(min(gd), t0 - args.context), t0 + args.context
    for t in range(lo, hi + 1):
        g, s = gd.get(t), sim.get(t)
        if not g and not s:
            continue
        gs = "gd y=%9.3f yv=%7.3f dead=%s" % (float(g["y"]), float(g.get("yv") or 0), g.get("dead")) if g else "gd —"
        ss = "sim y=%9.3f" % s[1] if s else "sim —"
        print("  t=%-6d %s | %s" % (t, gs, ss))

    if args.level_data and t0 in gd:
        hits = boxes_at(args.level_data, float(gd[t0]["x"]), float(gd[t0]["y"]))
        hits.sort(key=lambda o: (o.get("type", 0), o.get("id", 0)))
        print("objects overlapping the player at t=%d (uid, id, type, rect, f):" % t0)
        for obj in hits[:12]:
            print("  uid=%-6d id=%-5d type=%-3d rect=%s f=%s"
                  % (obj.get("uid"), obj.get("id", 0), obj.get("type", 0),
                     obj.get("rect"), obj.get("f")))
        if len(hits) > 12:
            print("  ... %d more" % (len(hits) - 12))
    return 1


if __name__ == "__main__":
    sys.exit(main())

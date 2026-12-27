#!/usr/bin/env python3
"""Regenerate tools/pgo/laplace.profdata from a corpus of level exports.

Build an instrumented apsim from the same sources first:
  clang++ -std=c++23 -O2 -ffp-contract=off -fno-fast-math -pthread -fprofile-instr-generate \
      sim/*.cpp tools/apsim.cpp -o apsim_pgo_instr
or on Windows, compile sim/*.cpp + tools/apsim.cpp with clang-cl /O2 /Ob2 /MT
-fprofile-instr-generate and link with the profile runtime from the LLVM install.

Then run this script with a directory containing <level_id>.objects.jsonl files
(most maintainers use the local 544-level export corpus), and pass the resulting
.profdata to CMake via -DLAPLACE_PGO_PROFILE=/abs/path/to/laplace.profdata.

The job list in training_set.json is deliberately disjoint from bench/suite.json:
ten trigger-heavy levels, ten large levels, ten ordinary levels and two high-TPS
levels. Each solve stops on a simulated-tick budget, so apsim returns non-zero;
that is expected and still produces a profile. Only the hot sim/search and load
paths are exercised (apsim has no mod UI).
"""
import argparse, concurrent.futures, glob, json, os, subprocess, sys, tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent


def as_runner_path(p, wine):
    p = str(Path(p).resolve())
    if not wine:
        return p
    return "Z:" + p.replace("/", "\\")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--apsim", required=True, help="instrumented apsim executable")
    ap.add_argument("--levels", required=True, help="directory containing <id>.objects.jsonl")
    ap.add_argument("--manifest", default=str(HERE / "training_set.json"))
    ap.add_argument("--out", default=str(HERE / "laplace.profdata"))
    ap.add_argument("--raw-dir", default=None, help="directory for .profraw files (default: alongside --out)")
    ap.add_argument("--profdata", default="llvm-profdata")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--skip-missing", action="store_true", help="skip manifest levels that are not in --levels")
    ap.add_argument("--wine", default=None, help="run the Windows apsim under this Wine/Proton binary")
    ap.add_argument("--wineprefix", default=None)
    ap.add_argument("--timeout", type=int, default=240, help="seconds per solve")
    args = ap.parse_args()

    wine = bool(args.wine)
    apsim = str(Path(args.apsim).resolve())
    levels = Path(args.levels).resolve()
    manifest = json.load(open(args.manifest))
    jobs = []
    for job in manifest:
        lv = levels / (str(job["level_id"]) + ".objects.jsonl")
        if not lv.exists():
            if args.skip_missing:
                print(f"skip {job['level_id']}: {lv} missing", file=sys.stderr)
                continue
            raise SystemExit(f"missing level export: {lv} (use --skip-missing to train on what is present)")
        jobs.append((job, lv))
    if not jobs:
        raise SystemExit("no training levels found")

    out = Path(args.out).resolve()
    raw_dir = Path(args.raw_dir).resolve() if args.raw_dir else Path(tempfile.mkdtemp(prefix="laplace-pgo-raw-"))
    raw_dir.mkdir(parents=True, exist_ok=True)
    for f in raw_dir.glob("*.profraw"):
        f.unlink()

    base_env = os.environ.copy()
    if wine:
        base_env["WINEDEBUG"] = "-all"
        if args.wineprefix:
            base_env["WINEPREFIX"] = str(Path(args.wineprefix).resolve())

    def run_one(item):
        idx, (job, lv) = item
        prof = raw_dir / f"{idx}_{job['level_id']}.profraw"
        env = dict(base_env, LLVM_PROFILE_FILE=as_runner_path(prof, wine))
        cmd = []
        if wine:
            cmd.append(args.wine)
        cmd.append(apsim)
        cmd += [
            "solve", as_runner_path(lv, wine),
            "--tps", str(job.get("tps", 240)),
            "--threads", "1",
            "--beam", "200",
            "--maxticks", str(job["maxticks"]),
            "--time", "600",
        ]
        try:
            p = subprocess.run(cmd, env=env, capture_output=True, text=True, errors="replace", timeout=args.timeout)
        except subprocess.TimeoutExpired:
            return idx, job["level_id"], "timeout", prof.exists() and prof.stat().st_size > 0
        line = next((x for x in p.stdout.splitlines() if x.startswith("result")), "")
        return idx, job["level_id"], line[:90], prof.exists() and prof.stat().st_size > 0

    # The self-test covers trigger/physics branches the solve budget may miss.
    test_prof = raw_dir / "test.profraw"
    test_env = dict(base_env, LLVM_PROFILE_FILE=as_runner_path(test_prof, wine))
    test_cmd = ([args.wine] if wine else []) + [apsim, "test"]
    p = subprocess.run(test_cmd, env=test_env, capture_output=True, text=True, errors="replace")
    print(f"test rc={p.returncode}: {(p.stdout.strip().splitlines() or [''])[-1]}")

    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
        for idx, lid, line, ok in ex.map(run_one, list(enumerate(jobs))):
            print(f"{idx:02d} {lid:>10} profraw={'ok' if ok else 'MISSING'} {line}")
    raws = sorted(str(f) for f in raw_dir.glob("*.profraw") if f.stat().st_size > 0)
    if not raws:
        raise SystemExit("no profile data was written")
    subprocess.run([args.profdata, "merge", "-o", str(out), *raws], check=True)
    print(f"wrote {out} ({out.stat().st_size} bytes) from {len(raws)} profile files")


if __name__ == "__main__":
    main()

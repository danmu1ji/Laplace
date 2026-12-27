#!/usr/bin/env python3
"""Symlink exported level JSONLs into sisyphus/levels, optionally writing unswept IDs."""
import argparse
from pathlib import Path

PROJECT_ROOT = Path(__file__).resolve().parents[3]
DEFAULT_SISYPHUS = PROJECT_ROOT / "sisyphus"


def routed_ids(routes_dir):
    out = set()
    if not routes_dir.exists():
        return out
    for r in routes_dir.iterdir():
        if not r.is_file():
            continue
        if r.name.endswith((".gdr.json", ".txt")):
            tok = r.name.split("@", 1)[0].split(".", 1)[0]
            if tok.isdigit():
                out.add(int(tok))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--sisyphus-dir", default=str(DEFAULT_SISYPHUS))
    ap.add_argument("--work-dir", default="", help="default: <sisyphus>/work/export")
    ap.add_argument("--ids-out", default="", help="write IDs of exported-but-unrouted levels here")
    args = ap.parse_args()
    S = Path(args.sisyphus_dir).resolve()
    work = Path(args.work_dir).resolve() if args.work_dir else S / "work" / "export"
    exported = work / "exported"
    levels = S / "levels"
    levels.mkdir(parents=True, exist_ok=True)
    added = skipped = 0
    for p in sorted(exported.glob("*.objects.jsonl")):
        tok = p.name.split(".", 1)[0]
        if not tok.isdigit():
            continue
        dst = levels / p.name
        if dst.exists() or dst.is_symlink():
            skipped += 1
            continue
        dst.symlink_to(p.resolve())
        added += 1
    all_ids = sorted(int(p.name.split(".", 1)[0]) for p in levels.glob("*.objects.jsonl") if p.name.split(".", 1)[0].isdigit())
    print(f"linked: added={added} skipped={skipped} levels_total={len(all_ids)}")
    if args.ids_out:
        already = routed_ids(S / "routes")
        unswept = [i for i in all_ids if i not in already]
        Path(args.ids_out).write_text("\n".join(map(str, unswept)) + ("\n" if unswept else ""))
        print(f"unswept={len(unswept)} -> {args.ids_out}")


if __name__ == "__main__":
    main()

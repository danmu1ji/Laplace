#!/usr/bin/env python3
"""Download raw GD level strings for pinned-list levels missing an export.

Polite sequential Boomlings client: generic User-Agent, configurable delay,
retries with exponential backoff, and resumable status JSON.
"""
import argparse, base64, gzip, json, time, urllib.error, urllib.parse, urllib.request
from pathlib import Path

PROJECT_ROOT = Path(__file__).resolve().parents[3]
DEFAULT_SISYPHUS = PROJECT_ROOT / "sisyphus"
S = DEFAULT_SISYPHUS
BASE = S / "work" / "export"
RAW = BASE / "raw"
STATUS_PATH = BASE / "download_status.json"
LEVELS_DIR = S / "levels"
UA = ""


def decode_level_string(raw):
    if not raw:
        return "", "empty"
    if raw.startswith("H4sI") or not raw.startswith("kS"):
        try:
            dec = gzip.decompress(base64.urlsafe_b64decode(raw + "=" * (-len(raw) % 4))).decode("utf-8", errors="replace")
            return dec, "b64url_gzip"
        except Exception:
            if ";" in raw and "," in raw:
                return raw, "plain"
            return "", "decode_failed"
    return raw, "plain"


def fetch_level(level_id, retries=3):
    url = "http://www.boomlings.com/database/downloadGJLevel22.php"
    body = urllib.parse.urlencode({"levelID": str(level_id), "secret": "Wmfd2893gb7"}).encode("ascii")
    last_err = None
    last_code = None
    for attempt in range(retries):
        try:
            req = urllib.request.Request(url, data=body, headers={"User-Agent": UA})
            with urllib.request.urlopen(req, timeout=30) as resp:
                last_code = resp.status
                txt = resp.read().decode("utf-8", errors="replace")
            if txt == "-1":
                last_err = "server_-1"
                if attempt < retries - 1:
                    time.sleep(0.8 * (attempt + 1))
                    continue
                return None, "deleted_or_missing_on_server", last_code, txt
            if txt == "" or (txt.startswith("-") and txt[1:].isdigit()):
                last_err = f"server_{txt}"
                if attempt < retries - 1:
                    time.sleep(1.5 * (2 ** attempt))
                    continue
                return None, f"server_error:{txt}", last_code, txt
            kv = {}
            parts = txt.split("#", 1)[0].split(":")
            for i in range(0, len(parts) - 1, 2):
                kv[parts[i]] = parts[i + 1]
            if "4" not in kv:
                return None, "missing_key_4", last_code, txt[:200]
            return kv, "ok", last_code, ""
        except urllib.error.HTTPError as e:
            last_code = e.code
            last_err = f"HTTP_{e.code}"
            if e.code in (429, 500, 502, 503, 504, 403):
                if attempt < retries - 1:
                    time.sleep(3.0 * (2 ** attempt))
                    continue
            return None, last_err, last_code, ""
        except Exception as e:
            last_err = str(e)
            if attempt < retries - 1:
                time.sleep(1.5 * (2 ** attempt))
                continue
            return None, last_err, last_code, ""
    return None, str(last_err), last_code, ""


def parse_args():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--sisyphus-dir", default=str(DEFAULT_SISYPHUS))
    ap.add_argument("--work-dir", default="", help="default: <sisyphus>/work/export")
    ap.add_argument("--delay", type=float, default=0.32, help="seconds between requests")
    ap.add_argument("--retries", type=int, default=3)
    ap.add_argument("--user-agent", default="", help="generic User-Agent header (empty default)")
    return ap.parse_args()


def main():
    global S, BASE, RAW, STATUS_PATH, LEVELS_DIR, UA
    args = parse_args()
    S = Path(args.sisyphus_dir).resolve()
    BASE = Path(args.work_dir).resolve() if args.work_dir else S / "work" / "export"
    RAW = BASE / "raw"
    RAW.mkdir(parents=True, exist_ok=True)
    STATUS_PATH = BASE / "download_status.json"
    LEVELS_DIR = S / "levels"
    UA = args.user_agent

    entries = []
    seen = set()
    for fn in ("aredl_top500.json", "ill_top500_22.json"):
        for x in json.loads((S / "lists" / fn).read_text()):
            lid = x.get("level_id")
            if not lid:
                continue
            lid = int(lid)
            if (LEVELS_DIR / f"{lid}.objects.jsonl").exists():
                continue
            if lid in seen:
                continue
            seen.add(lid)
            entries.append((lid, x.get("name", "")))
    status = {}
    if STATUS_PATH.exists():
        try:
            status = json.loads(STATUS_PATH.read_text())
        except Exception:
            status = {}
    ok = fail = reused = 0
    for idx, (lid, name) in enumerate(entries, 1):
        key = str(lid)
        raw_path = RAW / f"{lid}.levelstring.txt"
        if key in status and status[key].get("status") == "ok" and raw_path.exists() and raw_path.stat().st_size > 0:
            ok += 1
            reused += 1
            continue
        if key in status and status[key].get("status") in ("deleted_or_missing_on_server", "empty_levelstring"):
            fail += 1
            continue
        kv, st, http_code, snippet = fetch_level(lid, retries=args.retries)
        if st == "ok":
            ls_raw = kv.get("4", "").strip()
            if not ls_raw:
                status[key] = {"level_id": lid, "name": kv.get("2", name), "status": "empty_levelstring", "source": "boomlings"}
                fail += 1
            else:
                dec, enc = decode_level_string(ls_raw)
                raw_path.write_text(ls_raw)
                status[key] = {
                    "level_id": lid, "name": kv.get("2", name), "manifest_name": name, "status": "ok", "source": "boomlings",
                    "encoding": enc,
                    "game_version": int(kv["13"]) if str(kv.get("13", "")).isdigit() else None,
                    "length_code": int(kv["15"]) if str(kv.get("15", "")).isdigit() else None,
                    "platformer": str(kv.get("15", "")) == "5",
                    "two_player": str(kv.get("31", "")) == "1",
                    "approx_objects": int(kv["45"]) if str(kv.get("45", "")).isdigit() else dec.count(";"),
                    "level_version": int(kv["5"]) if str(kv.get("5", "")).isdigit() else 1,
                    "song_id": int(kv["35"]) if str(kv.get("35", "")).isdigit() else 0,
                    "audio_track": int(kv["12"]) if str(kv.get("12", "")).isdigit() else 0,
                    "coins": int(kv["37"]) if str(kv.get("37", "")).isdigit() else 0,
                    "stars": int(kv["18"]) if str(kv.get("18", "")).isdigit() else 0,
                    "demon": int(kv["17"]) if str(kv.get("17", "")).isdigit() else 0,
                    "raw_path": str(raw_path), "raw_bytes": len(ls_raw),
                    "decoded_bytes": len(dec), "decoded_semicolons": dec.count(";"),
                }
                ok += 1
        else:
            status[key] = {"level_id": lid, "name": name, "manifest_name": name, "status": st,
                           "http_code": http_code, "snippet": snippet[:120], "source": "boomlings"}
            fail += 1
            print(f"[{idx}/{len(entries)}] [FAIL] {lid} ({name}): {st} http={http_code}", flush=True)
        if idx % 10 == 0 or ok <= 5:
            STATUS_PATH.write_text(json.dumps(status, indent=2))
            if status[key]["status"] == "ok":
                print(f"[{idx}/{len(entries)}] [OK] {lid} ({status[key]['name']}) gv={status[key]['game_version']} 2P={status[key]['two_player']} bytes={status[key]['decoded_bytes']}", flush=True)
        time.sleep(args.delay)
    STATUS_PATH.write_text(json.dumps(status, indent=2))
    print(json.dumps({"targets": len(entries), "ok": ok, "reused": reused, "fail": fail,
                      "status_counts": {k: sum(1 for v in status.values() if v.get("status") == k) for k in set(v.get("status") for v in status.values())}}, indent=2), flush=True)


if __name__ == "__main__":
    main()

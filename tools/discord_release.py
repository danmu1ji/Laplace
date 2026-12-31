"""Posts a published GitHub release to Discord as the Laplace webhook.

python3 tools/discord_release.py EVENT.json [--dry-run]
EVENT.json is the GitHub `release` event. DISCORD_WEBHOOK_URL holds the webhook.
"""
import datetime
import json
import os
import re
import sys
import urllib.error
import urllib.request

HIGHLIGHTS = 7
COLOR = 0x5865F2
SKIPPED_SECTIONS = re.compile(r"known issues|benchmark|install", re.I)
# "- **Title:** text", "- **Title** (note): text" or "- **Title.** text"
HIGHLIGHT = re.compile(r"\*\*(.+?)[:.]?\*\*(?:\s*\([^)]*\))?:?\s*(.*)")


def first_sentence(text):
    sentence = re.split(r"(?<=[.!?])\s", text.strip(), maxsplit=1)[0]
    return sentence[:1].upper() + sentence[1:]


def clip(text, limit):
    return text if len(text) <= limit else text[: limit - 1].rstrip() + "…"


def read_notes(body):
    """Returns the opening sentence and the change bullets of the release notes."""
    intro, bullets, skipping, seen_heading = "", [], False, False
    for line in body.splitlines():
        if line.startswith("#"):
            seen_heading = True
            skipping = bool(SKIPPED_SECTIONS.search(line))
        elif re.match(r"[-*] ", line):
            if not skipping:
                bullets.append(line[2:].strip())
        elif line.strip() and not intro and not seen_heading:
            intro = first_sentence(line)
    return intro, bullets


def build_message(release):
    tag, url = release["tag_name"], release["html_url"]
    intro, bullets = read_notes(release.get("body") or "")
    kind = "beta" if release["prerelease"] else "version"
    lines = [clip(intro, 400) or f"A new Laplace {kind} is available.", ""]

    count = f" · {len(bullets)} change{'s' * (len(bullets) != 1)}" if bullets else ""
    lines += [f"**{tag}**{count}", ""]

    titled = [m for m in map(HIGHLIGHT.fullmatch, bullets) if m][:HIGHLIGHTS]
    if titled:
        lines += [f"- **{clip(m[1], 80)}.** {clip(first_sentence(m[2]), 240)}".rstrip() for m in titled]
        rest = len(bullets) - len(titled)
        if rest:
            lines += ["", f"**Plus {rest} more change{'s' * (rest != 1)}.**"]
    else:
        lines += [f"- {clip(first_sentence(b), 240)}" for b in bullets[:HIGHLIGHTS]]
    lines += ["", f"[Full changelog]({url})"]

    return {
        "embeds": [{
            "title": clip(release.get("name") or tag, 256),
            "url": url,
            "description": "\n".join(lines),
            "color": COLOR,
            "footer": {"text": tag},
            "timestamp": release["published_at"]
            or datetime.datetime.now(datetime.timezone.utc).isoformat(),
        }],
        "allowed_mentions": {"parse": []},
    }


def send(message, webhook):
    # Discord rejects urllib's default User-Agent.
    request = urllib.request.Request(
        webhook + "?wait=true",
        json.dumps(message).encode(),
        {"Content-Type": "application/json", "User-Agent": "Laplace-Releases/1.0"},
    )
    try:
        with urllib.request.urlopen(request, timeout=30) as response:
            print("posted message", json.load(response)["id"])
    except urllib.error.HTTPError as error:
        sys.exit(f"Discord refused the message: HTTP {error.code} {error.read().decode()[:300]}")


def main():
    with open(sys.argv[1], encoding="utf-8") as file:
        message = build_message(json.load(file)["release"])
    if "--dry-run" in sys.argv:
        print(json.dumps(message, indent=2, ensure_ascii=False))
        return
    webhook = os.environ.get("DISCORD_WEBHOOK_URL")
    if not webhook:
        sys.exit("DISCORD_WEBHOOK_URL is not set")
    send(message, webhook)


if __name__ == "__main__":
    main()

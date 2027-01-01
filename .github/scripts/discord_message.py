"""Turns a GitHub release (gh release view --json name,tagName,body,url) into a Discord webhook message."""
import json
import sys

LIMIT = 4000  # Discord allows 4096 characters in an embed's description

with open(sys.argv[1], encoding="utf-8") as file:
    release = json.load(file)
# Discord doesn't draw tables, so they're left to the release page.
lines = [line for line in release["body"].replace("\r\n", "\n").split("\n") if not line.startswith("|")]
more = f"\n\n[Downloads and full notes]({release['url']})"
text = ""
for line in lines:
    if len(text) + len(line) + len(more) + 1 > LIMIT:
        break
    text += line + "\n"
print(json.dumps({
    "embeds": [{"title": (release["name"] or release["tagName"])[:256], "url": release["url"],
                "description": text.strip() + more, "color": 0xC8963E}],
    "allowed_mentions": {"parse": []},
}))

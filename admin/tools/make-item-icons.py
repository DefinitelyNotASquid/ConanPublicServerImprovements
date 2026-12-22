"""Builds the app's item icons from a set of game item icons.

Usage: python make-item-icons.py <profile-catalog.json> <web root the icon paths are relative to>

The catalogue maps template IDs to icon files ("itemIcons": {"10001": "/assets/profile/abc.png"}). Each distinct
icon is saved as a 96 px WebP in ConanRconAdmin/wwwroot/items/, named after its source file, and items.json gets
the icon's name as a fourth column. Items with no icon keep three columns. Needs Pillow.
"""
import json
import pathlib
import sys

from PIL import Image

SIZE = 96
admin = pathlib.Path(__file__).resolve().parent.parent
items_path = admin / "ConanRconAdmin.Core" / "Data" / "items.json"
out = admin / "ConanRconAdmin" / "wwwroot" / "items"


def main(catalog_path: str, web_root: str) -> None:
    icons = json.loads(pathlib.Path(catalog_path).read_text(encoding="utf-8"))["itemIcons"]
    root = pathlib.Path(web_root)
    out.mkdir(parents=True, exist_ok=True)
    written = {}
    for source in sorted(set(icons.values())):
        name = pathlib.PurePosixPath(source).stem
        target = out / f"{name}.webp"
        if not target.exists():
            with Image.open(root / source.lstrip("/")) as image:
                image.convert("RGBA").resize((SIZE, SIZE), Image.Resampling.LANCZOS).save(
                    target, "WEBP", quality=82, method=6)
        written[source] = name
    rows = json.loads(items_path.read_text(encoding="utf-8"))
    with_icon = 0
    for row in rows:
        del row[3:]
        source = icons.get(str(row[0]))
        if source:
            row.append(written[source])
            with_icon += 1
    items_path.write_text(json.dumps(rows, ensure_ascii=False, separators=(",", ":")), encoding="utf-8")
    size = sum(f.stat().st_size for f in out.glob("*.webp"))
    print(f"{len(written)} icons ({size / 1e6:.1f} MB), {with_icon} of {len(rows)} items have one")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2])

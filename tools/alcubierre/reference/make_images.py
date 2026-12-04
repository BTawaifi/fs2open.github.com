"""Convert reference-solver PPM frames to PNG and build one contact sheet per scenario.

Usage: python make_images.py <output directory>
"""
import sys
from pathlib import Path

from PIL import Image, ImageDraw


def main() -> int:
    root = Path(sys.argv[1] if len(sys.argv) > 1 else "build/alcubierre-reference")
    sheets = root / "contact_sheets"
    sheets.mkdir(parents=True, exist_ok=True)
    for scene in sorted(p for p in root.iterdir() if p.is_dir() and p.name != "contact_sheets"):
        frames = sorted(scene.glob("*.ppm"))
        if not frames:
            continue
        images = []
        for ppm in frames:
            img = Image.open(ppm).convert("RGB")
            img.save(ppm.with_suffix(".png"))
            images.append((ppm.stem, img))
        w, h = images[0][1].size
        cols = min(4, len(images))
        rows = (len(images) + cols - 1) // cols
        label_h = 14
        sheet = Image.new("RGB", (cols * w, rows * (h + label_h)), (12, 12, 16))
        draw = ImageDraw.Draw(sheet)
        for i, (label, img) in enumerate(images):
            x, y = (i % cols) * w, (i // cols) * (h + label_h)
            sheet.paste(img, (x, y + label_h))
            draw.text((x + 3, y + 1), f"{scene.name}: {label}", fill=(230, 230, 230))
        sheet.save(sheets / f"{scene.name}.png")
    print(f"wrote PNG frames and contact sheets under {root}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

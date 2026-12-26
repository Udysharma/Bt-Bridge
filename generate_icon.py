from __future__ import annotations

from pathlib import Path
from PIL import Image, ImageDraw, ImageFont


def make_icon_image(size: int = 256) -> Image.Image:
    img = Image.new("RGBA", (size, size), (0, 0, 0, 0))

    # Build smooth diagonal gradient (#5b8cff -> #2dd4a0).
    grad = Image.new("RGBA", (size, size))
    px = grad.load()
    for y in range(size):
        for x in range(size):
            t = (x + y) / (2 * (size - 1))
            r = int(91 * (1 - t) + 45 * t)
            g = int(140 * (1 - t) + 212 * t)
            b = int(255 * (1 - t) + 160 * t)
            px[x, y] = (r, g, b, 255)

    mask = Image.new("L", (size, size), 0)
    mdraw = ImageDraw.Draw(mask)
    pad = int(size * 0.06)
    radius = int(size * 0.24)
    mdraw.rounded_rectangle((pad, pad, size - pad, size - pad), radius=radius, fill=255)
    img.paste(grad, (0, 0), mask)

    draw = ImageDraw.Draw(img)
    text = "BT"
    font_size = int(size * 0.44)
    font = None
    for candidate in ("C:/Windows/Fonts/segoeuib.ttf", "C:/Windows/Fonts/arialbd.ttf"):
        if Path(candidate).exists():
            font = ImageFont.truetype(candidate, font_size)
            break
    if font is None:
        font = ImageFont.load_default()

    bbox = draw.textbbox((0, 0), text, font=font)
    tw, th = bbox[2] - bbox[0], bbox[3] - bbox[1]
    tx = (size - tw) / 2 - bbox[0]
    ty = (size - th) / 2 - bbox[1]
    draw.text((tx, ty), text, font=font, fill=(9, 17, 31, 255))
    return img


def main() -> None:
    out_dir = Path(__file__).resolve().parent / "assets"
    out_dir.mkdir(parents=True, exist_ok=True)
    ico_path = out_dir / "bt_bridge.ico"
    png_path = out_dir / "bt_bridge.png"
    base = make_icon_image(256)
    base.save(png_path, format="PNG")
    base.save(ico_path, format="ICO", sizes=[(16, 16), (32, 32), (48, 48), (64, 64), (128, 128), (256, 256)])
    print(f"Generated {ico_path} and {png_path}")


if __name__ == "__main__":
    main()

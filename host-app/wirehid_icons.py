from __future__ import annotations

from pathlib import Path

from PIL import Image, ImageDraw


ROOT = Path(__file__).resolve().parent
PNG_PATH = ROOT / "icon.png"
ICO_PATH = ROOT / "runtime" / "wirehid.ico"
TRAY_ICON_DIR = ROOT / "runtime" / "tray-icons"

TRAY_COLORS = {
    "default": None,
    "connected": "#22c55e",
    "disconnected": "#ef4444",
    "reconnecting": "#f59e0b",
}


def _save_ico(image: Image.Image, target: Path) -> Path:
    target.parent.mkdir(parents=True, exist_ok=True)
    image.save(target, format="ICO", sizes=[(16, 16), (24, 24), (32, 32), (48, 48), (64, 64), (128, 128), (256, 256)])
    return target


def _add_status_badge(image: Image.Image, color: str) -> Image.Image:
    result = image.copy()
    draw = ImageDraw.Draw(result)
    width, height = result.size
    radius = max(14, width // 4)
    margin = max(4, width // 28)
    center_x = width - radius - margin
    center_y = height - radius - margin
    outer_width = max(5, width // 28)
    inner_width = max(2, width // 80)
    draw.ellipse(
        (
            center_x - radius - outer_width,
            center_y - radius - outer_width,
            center_x + radius + outer_width,
            center_y + radius + outer_width,
        ),
        fill="#0b0f14",
    )
    draw.ellipse(
        (center_x - radius, center_y - radius, center_x + radius, center_y + radius),
        fill=color,
        outline="#ffffff",
        width=inner_width,
    )
    return result


def ensure_ico() -> Path | None:
    if not PNG_PATH.exists():
        return None

    if ICO_PATH.exists() and ICO_PATH.stat().st_mtime >= PNG_PATH.stat().st_mtime:
        return ICO_PATH

    with Image.open(PNG_PATH) as image:
        image = image.convert("RGBA")
        _save_ico(image, ICO_PATH)
    return ICO_PATH


def ensure_status_icos() -> dict[str, Path]:
    if not PNG_PATH.exists():
        return {}

    TRAY_ICON_DIR.mkdir(parents=True, exist_ok=True)
    result: dict[str, Path] = {}
    with Image.open(PNG_PATH) as raw_image:
        base_image = raw_image.convert("RGBA")

        for state, color in TRAY_COLORS.items():
            target = TRAY_ICON_DIR / f"{state}.ico"
            image = base_image if color is None else _add_status_badge(base_image, color)
            result[state] = _save_ico(image, target)

    return result

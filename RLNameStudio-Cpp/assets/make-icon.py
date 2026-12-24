"""Renders icon.svg and icon-small.svg into app.ico and icon.png.

Only needed after changing the drawings: python make-icon.py (needs Pillow and Microsoft Edge).
"""
import io
import pathlib
import struct
import subprocess
import tempfile

from PIL import Image

HERE = pathlib.Path(__file__).resolve().parent
EDGE = r"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe"
SMALL = (16, 20, 24, 32, 40)
LARGE = (48, 64, 128, 256)


def render(name):
    """Draws the SVG at 1024 px on a transparent background."""
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as folder:
        folder = pathlib.Path(folder)
        svg = (HERE / name).read_text(encoding="utf-8")
        page = folder / "page.html"
        page.write_text("<style>body{margin:0}svg{display:block;width:1024px;height:1024px}</style>" + svg, encoding="utf-8")
        shot = folder / "shot.png"
        subprocess.run([EDGE, "--headless=new", "--disable-gpu", "--hide-scrollbars", "--force-device-scale-factor=1",
                        "--default-background-color=00000000", "--window-size=1024,1200", f"--user-data-dir={folder / 'profile'}",
                        f"--screenshot={shot}", page.as_uri()], check=True, capture_output=True, timeout=50)
        with Image.open(shot) as image:
            return image.convert("RGBA").crop((0, 0, 1024, 1024))


def png(image, size):
    out = io.BytesIO()
    image.resize((size, size), Image.Resampling.LANCZOS).save(out, "PNG", optimize=True)
    return out.getvalue()


small, large = render("icon-small.svg"), render("icon.svg")
frames = [(size, png(small, size)) for size in SMALL] + [(size, png(large, size)) for size in LARGE]
offset = 6 + 16 * len(frames)
header, data = struct.pack("<HHH", 0, 1, len(frames)), b""
for size, frame in frames:
    header += struct.pack("<BBBBHHII", size % 256, size % 256, 0, 0, 1, 32, len(frame), offset + len(data))
    data += frame
(HERE / "app.ico").write_bytes(header + data)
(HERE / "icon.png").write_bytes(png(large, 512))
print("app.ico", len(header + data), "bytes,", ", ".join(str(size) for size, _ in frames))

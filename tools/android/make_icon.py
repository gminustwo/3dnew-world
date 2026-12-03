"""The Android app's launcher icon, from the PC versions' docs/icon/icon_1024.png (run again when that changes).
py -E tools/android/make_icon.py   (Pillow + numpy)

Writes android/app/src/main/res: an adaptive icon (API 26+, all of this app's Android versions) - the tile's red as the
background, its gold star and white "3DW" as the foreground, unmixed from the red so the edges stay smooth, scaled into
the launcher's 66 dp safe circle; the foreground's shape is also the monochrome layer (Android 13+ themed icons). And
the plain tile as ic_launcher.png for launchers that ignore adaptive icons."""
import os
import numpy as np
from PIL import Image

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..')
SRC = os.path.join(ROOT, 'docs', 'icon', 'icon_1024.png')
RES = os.path.join(ROOT, 'android', 'app', 'src', 'main', 'res')
DENSITIES = {'mdpi': 1.0, 'hdpi': 1.5, 'xhdpi': 2.0, 'xxhdpi': 3.0, 'xxxhdpi': 4.0}
RED = np.array([214, 38, 46])
GOLD = np.array([255, 206, 60])
WHITE = np.array([255, 255, 255])
STAR_TEXT_SPLIT = 550  # (rows above: the star; below: the text)

src = np.asarray(Image.open(SRC).convert('RGBA')).astype(np.float64)
rgb = src[..., :3]

# the star and the text over the red: pixel = a * color + (1 - a) * red, solved on the green channel
fg = np.zeros(src.shape[:2] + (4,), np.float64)
rows = np.arange(src.shape[0])[:, None]
color = np.where((rows < STAR_TEXT_SPLIT)[..., None], GOLD, WHITE)
alpha = (rgb[..., 1] - RED[1]) / (color[..., 1] - RED[1])
# only inside the tile's red face, clear of its gold border's soft edge (the star and the text sit well inside)
yy, xx = np.mgrid[0:src.shape[0], 0:src.shape[1]]
face = (xx > 160) & (xx < 864) & (yy > 120) & (yy < 870) & (src[..., 3] == 255)
alpha = np.clip(np.where(face, alpha, 0), 0, 1)
alpha[alpha < 0.01] = 0
fg[..., :3] = color
fg[..., 3] = alpha * 255
ys, xs = np.where(alpha > 0.02)
x0, y0, x1, y1 = xs.min(), ys.min(), xs.max() + 1, ys.max() + 1
content = Image.fromarray(fg[y0:y1, x0:x1].round().astype(np.uint8), 'RGBA')

def foreground(px):
    """108 dp layer at px pixels; the content's corners inside the 66 dp circle around its middle."""
    w, h = content.size
    safe = px * 66 / 108
    s = safe / (w * w + h * h) ** 0.5
    c = content.resize((max(1, round(w * s)), max(1, round(h * s))), Image.LANCZOS)
    layer = Image.new('RGBA', (px, px), (0, 0, 0, 0))
    layer.alpha_composite(c, ((px - c.width) // 2, (px - c.height) // 2))
    return layer

tile = Image.open(SRC).convert('RGBA')
for name, k in DENSITIES.items():
    d = os.path.join(RES, 'mipmap-' + name)
    os.makedirs(d, exist_ok=True)
    tile.resize((round(48 * k), round(48 * k)), Image.LANCZOS).save(os.path.join(d, 'ic_launcher.png'), optimize=True)
    foreground(round(108 * k)).save(os.path.join(d, 'ic_launcher_foreground.png'), optimize=True)

os.makedirs(os.path.join(RES, 'mipmap-anydpi-v26'), exist_ok=True)
with open(os.path.join(RES, 'mipmap-anydpi-v26', 'ic_launcher.xml'), 'w', newline='\n') as f:
    f.write('<?xml version="1.0" encoding="utf-8"?>\n'
            '<!-- tools/android/make_icon.py, from docs/icon/icon_1024.png -->\n'
            '<adaptive-icon xmlns:android="http://schemas.android.com/apk/res/android">\n'
            '    <background android:drawable="@color/ic_launcher_background" />\n'
            '    <foreground android:drawable="@mipmap/ic_launcher_foreground" />\n'
            '    <monochrome android:drawable="@mipmap/ic_launcher_foreground" />\n'
            '</adaptive-icon>\n')
with open(os.path.join(RES, 'values', 'ic_launcher_background.xml'), 'w', newline='\n') as f:
    f.write('<?xml version="1.0" encoding="utf-8"?>\n'
            '<!-- the PC icon\'s red (tools/android/make_icon.py) -->\n'
            '<resources>\n'
            '    <color name="ic_launcher_background">#%02X%02X%02X</color>\n'
            '</resources>\n' % tuple(RED))
print('content', (x0, y0, x1, y1), '->', RES)

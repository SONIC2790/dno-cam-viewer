# Картинки мастера установки (Inno Setup): слева — логотип DNO-iT, справа вверху — значок программы.
# Запуск: python packaging/windows/make_wizard_images.py  (нужен Pillow)
import os
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
RES = os.path.join(HERE, '..', '..', 'resources')


def on_white(img):
    bg = Image.new('RGBA', img.size, (255, 255, 255, 255))
    bg.alpha_composite(img.convert('RGBA'))
    return bg.convert('RGB')


def fit(img, w, h, pad):
    im = img.copy()
    im.thumbnail((w - 2 * pad, h - 2 * pad), Image.LANCZOS)
    return im


logo = Image.open(os.path.join(RES, 'dno_logo_black.png')).convert('RGBA')
logo = logo.crop(logo.getbbox())  # без пустых полей
icon = Image.open(os.path.join(RES, 'app_icon_512.png')).convert('RGBA')

# Inno Setup выбирает размер под масштаб экрана: 100 %, 125 %, 150 %, 175 %, 200 %
for scale in (100, 125, 150, 175, 200):
    W, H = 164 * scale // 100, 314 * scale // 100
    canvas = Image.new('RGBA', (W, H), (255, 255, 255, 255))
    lg = fit(logo, W, H, 10 * scale // 100)
    canvas.alpha_composite(lg, ((W - lg.width) // 2, (H - lg.height) // 2))
    on_white(canvas).save(os.path.join(HERE, f'wizard_{scale}.bmp'))

    s = 55 * scale // 100
    small = Image.new('RGBA', (s, s), (255, 255, 255, 255))
    ic = icon.resize((s, s), Image.LANCZOS)
    small.alpha_composite(ic)
    on_white(small).save(os.path.join(HERE, f'small_{scale}.bmp'))
print('ok')

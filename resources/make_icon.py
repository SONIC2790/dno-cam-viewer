# Значок программы: синяя камера (тот же рисунок, что Theme::icon("camera")).
# Запуск: python make_icon.py  ->  app_icon.png, app_icon_512.png, app.ico
from PIL import Image, ImageDraw
import os

HERE = os.path.dirname(os.path.abspath(__file__))
BLUE = (33, 150, 243, 255)


def camera(size):
    S = 2048          # рисуем крупно и уменьшаем — сглаживание
    k = S / 24.0      # сетка 24x24, как в Theme.cpp
    w = max(1.8, 2.2 if size <= 32 else 1.8)  # на маленьких размерах линия чуть толще
    img = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    lw = int(w * k)
    # корпус
    d.rounded_rectangle((3 * k, 7 * k, 16 * k, 17 * k), radius=int(2 * k), outline=BLUE, width=lw)
    # объектив-треугольник
    pts = [(16 * k, 10.5 * k), (21 * k, 7.5 * k), (21 * k, 16.5 * k), (16 * k, 13.5 * k)]
    d.line(pts + [pts[0]], fill=BLUE, width=lw, joint='curve')
    for x, y in pts:
        d.ellipse((x - lw / 2, y - lw / 2, x + lw / 2, y + lw / 2), fill=BLUE)
    # точка
    r = 1.3 * k + lw / 2
    d.ellipse((7 * k - r, 12 * k - r, 7 * k + r, 12 * k + r), fill=BLUE)
    return img.resize((size, size), Image.LANCZOS)


sizes = [16, 24, 32, 48, 64, 128, 256]
imgs = [camera(s) for s in sizes]
imgs[-1].save(os.path.join(HERE, 'app_icon.png'))
camera(512).save(os.path.join(HERE, 'app_icon_512.png'))
imgs[-1].save(os.path.join(HERE, 'app.ico'), sizes=[(s, s) for s in sizes], append_images=imgs[:-1])
print('ok')

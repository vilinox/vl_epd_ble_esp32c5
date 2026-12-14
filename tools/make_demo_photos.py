#!/usr/bin/env python3
"""
生成出厂演示用的三张"照片": 海边日落、雪山、热气球。全部是程序画的, 没有版权和肖像问题。
想换成真照片, 直接把图片放进 defaults/photos 并改 defaults/manifest.json 即可, 不需要这个脚本。

  python3 tools/make_demo_photos.py        # 输出到 defaults/photos/*.jpg
"""
import math
import os
import numpy as np
from PIL import Image, ImageDraw, ImageFilter

W, H, S = 480, 720, 2                      # S: 超采样倍数
OUT = os.path.join(os.path.dirname(__file__), "..", "defaults", "photos")


def gradient(stops):
    """竖直渐变。stops: [(位置 0~1, (r,g,b)), ...]"""
    ys = np.linspace(0, 1, H * S)
    pos = [p for p, _ in stops]
    img = np.stack([np.interp(ys, pos, [c[k] for _, c in stops]) for k in range(3)], axis=1)
    return np.repeat(img[:, None, :], W * S, axis=1)


def finish(arr, name):
    im = Image.fromarray(np.clip(arr, 0, 255).astype(np.uint8)).resize((W, H), Image.LANCZOS)
    im.save(os.path.join(OUT, name), quality=93)
    print("写出", name)


def glow(cx, cy, r):
    y, x = np.mgrid[0:H * S, 0:W * S]
    d = np.hypot(x - cx * S, y - cy * S) / (r * S)
    return np.exp(-d * d)[..., None]


def ridge(seed, base, amp, rough=4):
    """一条山脊线: 每列的高度 (像素, 已乘 S)"""
    rng = np.random.default_rng(seed)
    x = np.linspace(0, 1, W * S)
    y = np.zeros_like(x)
    for k in range(1, rough + 1):
        y += rng.uniform(0.4, 1) / k * np.sin(2 * math.pi * (k * rng.uniform(0.6, 1.4) * x + rng.uniform()))
    y = (y - y.min()) / (y.max() - y.min())
    return (base - amp * y) * S


def below(line):
    y = np.mgrid[0:H * S, 0:W * S][0]
    return (y >= line[None, :])[..., None]


def sunset():
    a = gradient([(0, (28, 52, 130)), (0.32, (120, 80, 150)), (0.5, (240, 120, 60)), (0.62, (255, 200, 70)),
                  (0.621, (235, 150, 60)), (0.8, (60, 70, 130)), (1, (14, 24, 70))])
    a += glow(240, 446, 150) * np.array([70, 60, 20])
    a = np.where(glow(240, 420, 46) > math.exp(-1), np.array([255, 246, 190]), a)
    horizon = int(0.62 * H * S)
    a[horizon:] = gradient([(0, (235, 150, 60)), (0.62, (235, 150, 60)), (0.8, (60, 70, 130)), (1, (14, 24, 70))])[horizon:]
    # 海面上的倒影: 越往下越宽的亮条
    rng = np.random.default_rng(3)
    im = Image.fromarray(np.clip(a, 0, 255).astype(np.uint8))
    d = ImageDraw.Draw(im)
    for i in range(46):
        y = horizon + 8 * S + int((H * S - horizon) * (i / 46) ** 1.3)
        half = (14 + i * 3.2 + rng.uniform(-8, 8)) * S
        cx = 240 * S + rng.uniform(-10, 10) * S
        d.rounded_rectangle([cx - half, y, cx + half, y + (2 + i // 12) * S], radius=2 * S, fill=(255, 226, 120))
    a = np.asarray(im).astype(float)
    # 远处的岛和近处的礁石
    a = np.where(below(ridge(11, 452, 30)) & (np.mgrid[0:H * S, 0:W * S][0] < horizon)[..., None], (40, 36, 70), a)
    a = np.where(below(ridge(5, 700, 70, rough=6)), (12, 10, 22), a)
    finish(a, "sunset.jpg")


def mountain():
    a = gradient([(0, (30, 90, 200)), (0.45, (140, 190, 240)), (0.7, (230, 240, 250)), (1, (230, 240, 250))])
    a += glow(380, 110, 60) * np.array([120, 110, 60])
    layers = [(21, 430, 250, (150, 170, 210)), (22, 500, 200, (90, 120, 180)), (23, 560, 150, (50, 110, 90)),
              (24, 640, 110, (30, 80, 50)), (25, 720, 70, (16, 44, 30))]
    y = np.mgrid[0:H * S, 0:W * S][0]
    for i, (seed, base, amp, color) in enumerate(layers):
        line = ridge(seed, base, amp, rough=7)
        a = np.where(below(line), color, a)
        if i < 2:                           # 远处两层带雪顶
            snow = (y >= line[None, :]) & (y < line[None, :] + (60 - 20 * i) * S * (0.6 + 0.4 * np.sin(np.arange(W * S) / (9 * S)))[None, :])
            a = np.where(snow[..., None], (250, 250, 255), a)
        # 每层底部加一点雾气
        haze = np.clip((y - line[None, :]) / (160 * S), 0, 1)[..., None] * below(line)
        a = a + haze * (np.array([235, 240, 250]) - a) * (0.5 if i < 3 else 0.0)
    finish(a, "mountain.jpg")


def balloons():
    a = gradient([(0, (40, 120, 220)), (0.6, (150, 205, 245)), (0.85, (255, 235, 190)), (1, (255, 215, 150))])
    im = Image.fromarray(np.clip(a, 0, 255).astype(np.uint8))
    d = ImageDraw.Draw(im)
    for cx, cy, r in [(110, 120, 60), (360, 80, 80), (260, 250, 50), (60, 330, 70)]:      # 云
        for dx, dy, k in [(-0.7, 0.1, 0.6), (0, -0.2, 0.8), (0.7, 0.1, 0.55), (0, 0.2, 0.9)]:
            d.ellipse([(cx + dx * r - k * r) * S, (cy + dy * r * 0.5 - k * r * 0.5) * S,
                       (cx + dx * r + k * r) * S, (cy + dy * r * 0.5 + k * r * 0.5) * S], fill=(255, 255, 255))
    im = im.filter(ImageFilter.GaussianBlur(3 * S))
    d = ImageDraw.Draw(im)

    def balloon(cx, cy, r, colors):
        n = len(colors) * 2
        for i in range(n):                  # 竖条纹: 用一组越来越窄的椭圆叠出球面感
            w = r * math.cos(math.pi * i / (2 * n))
            d.ellipse([(cx - w) * S, (cy - r) * S, (cx + w) * S, (cy + r * 1.15) * S], fill=colors[i % len(colors)])
        d.polygon([((cx - r * 0.42) * S, (cy + r * 0.95) * S), ((cx + r * 0.42) * S, (cy + r * 0.95) * S),
                   ((cx + r * 0.16) * S, (cy + r * 1.5) * S), ((cx - r * 0.16) * S, (cy + r * 1.5) * S)], fill=colors[0])
        d.rectangle([(cx - r * 0.16) * S, (cy + r * 1.58) * S, (cx + r * 0.16) * S, (cy + r * 1.8) * S], fill=(90, 50, 20))
        for sx in (-1, 1):
            d.line([((cx + sx * r * 0.16) * S, (cy + r * 1.5) * S), ((cx + sx * r * 0.16) * S, (cy + r * 1.6) * S)],
                   fill=(40, 30, 20), width=S)

    balloon(165, 250, 118, [(220, 30, 30), (255, 215, 0), (255, 255, 255)])
    balloon(372, 420, 70, [(30, 90, 200), (255, 255, 255), (255, 215, 0)])
    balloon(92, 520, 44, [(30, 150, 80), (255, 215, 0)])
    balloon(400, 170, 30, [(220, 30, 30), (255, 255, 255)])
    a = np.asarray(im).astype(float)
    a = np.where(below(ridge(31, 705, 40, rough=5)), (40, 110, 60), a)       # 地平线上的树林
    finish(a, "balloons.jpg")


if __name__ == "__main__":
    os.makedirs(OUT, exist_ok=True)
    sunset()
    mountain()
    balloons()

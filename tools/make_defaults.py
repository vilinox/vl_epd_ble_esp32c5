#!/usr/bin/env python3
"""
按 defaults/manifest.json 把出厂演示内容打包成 defaults/defaults.bin (烧到 defaults 分区)。
固件第一次开机、或长按 BOOT 5 秒时, 把里面的内容装进四个模块。

  python3 tools/make_defaults.py                  # 生成 defaults.bin 和总览图 preview.png

同时把每一帧的图和一份目录写到 ios/EinkBadge/Factory, 编进 App。工卡在状态里报告哪些位置还是出厂内容,
App 就用这里的图做缩略图。所以改了出厂内容, 固件和 App 要一起更新。

语言: 清单里一项除了 file 还可以有 file_zh, 这时英文、中文各打包一帧, 固件按语言装其中一份
(默认英文, App 是中文时改成中文)。name 是英文名, name_zh 是中文名。清单的 widths 也分 widths / widths_zh。

图片怎么处理:
  - 480x720 且只含屏的六种原生色的图 (frames/ 里由 App 导出的那些): 原样打包, 不加杂点
  - 其他图片: 当照片处理, 居中裁成 2:3 后抖动。清单里可以给单张照片写
    gamma / white_point / contrast / saturation / crop_x / crop_y, 含义同 img2epd.py

defaults.bin 格式 (小端):
  0    "EBDF"
  4    版本 = 2
  5    帧数 n
  6    开机显示的模块, 7 第几张
  8    清单的状态数据, 英文: 项数, 完成位图, 每项文字宽度 8 x u16 (共 18 字节)
  26   清单的状态数据, 中文: 同上
  48   n 条目录, 每条 8 字节: 模块, 第几张, 语言 (0 不分语言, 1 只给英文, 2 只给中文), 保留, 这一帧的 CRC32
  252  前 252 字节的 CRC32
  256  n 帧, 每帧 172800 字节, 屏的显存顺序
"""
import json
import os
import re
import shutil
import struct
import sys
import zlib
import numpy as np
from PIL import Image, ImageEnhance, ImageOps

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "esp32c5_epd_photo", "tools"))
import img2epd as epd                                       # noqa: E402

W, H = epd.W, epd.H
DIR = os.path.join(HERE, "..", "defaults")
APP_DIR = os.path.join(HERE, "..", "..", "ios", "EinkBadge", "Factory")
MODULES = ["photo", "wallpaper", "badge", "todo"]
CAPACITY = [10, 10, 1, 1]
HEADER = 256
DIRECTORY = 48
MAX_ENTRIES = (HEADER - 4 - DIRECTORY) // 8
LANGS = [("", 1, "英文"), ("_zh", 2, "中文")]              # 清单里键名的后缀, 目录里的语言字节
FRAME = W * H // 2
REAL, NORM = epd.build_palettes()


def native_indices(im, palette):
    """图里每个像素都是六种原生色之一时返回色号数组, 否则返回 None"""
    if im.size != (W, H):
        return None
    px = np.asarray(im, dtype=np.int32)
    idx = np.full((H, W), -1)
    for i, color in enumerate(palette):
        idx[(px == np.array(color)).all(axis=2)] = i
    return None if (idx < 0).any() else idx


def photo_indices(im, item):
    sw, sh = im.size
    if sw * H > sh * W:
        cw = round(sh * W / H); x0 = round((sw - cw) * item.get("crop_x", 0.5))
        im = im.crop((x0, 0, x0 + cw, sh))
    else:
        ch = round(sw * H / W); y0 = round((sh - ch) * item.get("crop_y", 0.5))
        im = im.crop((0, y0, sw, y0 + ch))
    im = im.resize((W, H), Image.LANCZOS)
    im = ImageEnhance.Contrast(im).enhance(item.get("contrast", 1.10))
    im = ImageEnhance.Color(im).enhance(item.get("saturation", 1.35))
    lin = epd.srgb_to_linear(np.asarray(im, dtype=np.float64) / 255.0)
    lin = np.clip(lin / item.get("white_point", 1.0), 0, 1) ** item.get("gamma", 0.65)
    return epd.dither(epd.gamut_map(lin, NORM), NORM, 0.05)


def pack(idx):
    codes = np.array([p[0] for p in epd.PANEL], dtype=np.uint8)[idx]
    panel = np.ascontiguousarray(codes[:, ::-1].T)          # 第 0 行 = 图像最右一列
    return ((panel[:, 0::2] << 4) | panel[:, 1::2]).astype(np.uint8).tobytes()


def main():
    manifest = json.load(open(os.path.join(DIR, "manifest.json"), encoding="utf-8"))
    palette = json.load(open(os.path.join(DIR, "frames", "export.json"), encoding="utf-8"))["palette"]

    entries, frames, thumbs, pages = [], [], [], []

    def add(mod, i, lang, item, file, label):
        """打包一帧, 返回给 App 用的图片文件名 (不带扩展名)"""
        im = ImageOps.exif_transpose(Image.open(os.path.join(DIR, file))).convert("RGB")
        idx = native_indices(im, palette)
        kind = "原样"
        if idx is None:
            idx, kind = photo_indices(im, item), "抖动"
        frame = pack(idx)
        entries.append((mod, i, lang, zlib.crc32(frame)))
        frames.append(frame)
        thumbs.append((epd.linear_to_srgb(NORM)[idx] * 255).round().astype(np.uint8))
        print(f"  {MODULES[mod]} 第 {i + 1} 张  {label}  ({kind})")
        return f"factory_{mod}_{i}" + ("_zh" if lang == 2 else "")

    for mod, key in enumerate(MODULES):
        items = manifest.get(key) or []
        if isinstance(items, dict):
            items = [items]
        if len(items) > CAPACITY[mod]:
            sys.exit(f"{key} 最多 {CAPACITY[mod]} 项, 清单里有 {len(items)} 项")
        for i, item in enumerate(items):
            name, name_zh = item.get("name", ""), item.get("name_zh", item.get("name", ""))
            page = {"module": mod, "index": i, "name": name, "name_zh": name_zh}
            if "file_zh" in item:                           # 英文、中文各一帧
                page["file"] = add(mod, i, 1, item, item["file"], f"{name} (英文)")
                page["file_zh"] = add(mod, i, 2, item, item["file_zh"], f"{name_zh} (中文)")
            else:
                page["file"] = add(mod, i, 0, item, item["file"], name_zh or item["file"])
            m = re.search(r"wallpaper_(\d+)\.png$", item["file"])
            if mod == 1 and m:
                page["wallpaper"] = int(m.group(1))         # App 里内置壁纸的编号
            pages.append(page)
    if len(entries) > MAX_ENTRIES:
        sys.exit(f"最多 {MAX_ENTRIES} 帧, 清单里有 {len(entries)} 帧")

    todo = manifest.get("todo") or {}
    count = todo.get("count", len(todo.get("widths", [])))
    done = sum(1 << i for i in todo.get("done", []))
    metas = b""
    for suffix, _, label in LANGS:
        widths = list(todo.get("widths" + suffix, todo.get("widths", [])))
        if count > 8 or len(widths) > 8:
            sys.exit("清单最多 8 项")
        if todo and len(widths) != count:
            sys.exit(f"清单的{label}文字宽度有 {len(widths)} 个, 应该是 {count} 个")
        metas += struct.pack("<BB8H", count, done, *(widths + [0] * (8 - len(widths))))
    start = manifest.get("startup", {})
    start_mod = MODULES.index(start.get("module", "photo"))
    start_idx = start.get("index", 0)
    if (start_mod, start_idx) not in [(m, i) for m, i, _, _ in entries]:
        sys.exit("startup 指向的内容不在清单里")

    head = b"EBDF" + struct.pack("<BBBB", 2, len(entries), start_mod, start_idx) + metas
    head = head.ljust(DIRECTORY, b"\0") + b"".join(struct.pack("<BBBBI", m, i, lang, 0, crc)
                                                   for m, i, lang, crc in entries)
    head = head.ljust(HEADER - 4, b"\0")
    head += struct.pack("<I", zlib.crc32(head))
    out = os.path.join(DIR, "defaults.bin")
    with open(out, "wb") as f:
        f.write(head)
        for frame in frames:
            assert len(frame) == FRAME
            f.write(frame)
    print(f"写出 {os.path.relpath(out)}: {len(frames)} 帧, {os.path.getsize(out)} 字节")

    # 给 App 的那一套
    shutil.rmtree(APP_DIR, ignore_errors=True)
    os.makedirs(APP_DIR)
    names = [name for page in pages for name in [page["file"]] + ([page["file_zh"]] if "file_zh" in page else [])]
    for name, t in zip(names, thumbs):
        Image.fromarray(t).save(os.path.join(APP_DIR, name + ".png"), optimize=True)
    with open(os.path.join(APP_DIR, "factory.json"), "w", encoding="utf-8") as f:
        json.dump({"pages": pages}, f, ensure_ascii=False, indent=2)
    print(f"写出 {os.path.relpath(APP_DIR)}: {len(names)} 张图和 factory.json")

    # 总览图: 每帧缩到 1/3
    sheet = Image.new("RGB", (len(thumbs) * 170 + 10, 260), "white")
    for i, t in enumerate(thumbs):
        sheet.paste(Image.fromarray(t).resize((160, 240), Image.LANCZOS), (10 + i * 170, 10))
    sheet.save(os.path.join(DIR, "preview.png"))


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""
从电脑通过 BLE 操作工卡, 用来验证固件和协议 (协议见 ../PROTOCOL.md)。

用法:
  python send_image.py photo.bin [-m 模块] [-i 第几张] [--no-show]   发一帧
  python send_image.py --show   -m 模块 -i 第几张                     显示已存的一张
  python send_image.py --delete -m 模块 -i 第几张                     删除一张
  python send_image.py --todo 项数,完成位图[,刷屏0或1]                 设置清单状态
  python send_image.py --lang en|zh                                   设置出厂内容的语言
  python send_image.py --status                                       只读状态
  python send_image.py --info                                         读设备信息

模块: 0 照片(最多 10 张)  1 壁纸(最多 10 张)  2 工牌(1 张)  3 清单(1 张底图)
photo.bin 是 img2epd.py 生成的 172800 字节帧数据。
依赖: bleak
"""
import argparse
import asyncio
import struct
import sys
import time
import zlib

from bleak import BleakClient, BleakScanner

SVC = "8e1a0001-6b2d-4c3f-9a57-3d4e5f607182"
CTRL = "8e1a0002-6b2d-4c3f-9a57-3d4e5f607182"
DATA = "8e1a0003-6b2d-4c3f-9a57-3d4e5f607182"
INFO = "8e1a0004-6b2d-4c3f-9a57-3d4e5f607182"

STATES = ["IDLE", "PREPARING", "RECEIVING", "REFRESHING", "DONE", "ERROR"]
ERRORS = ["无", "长度不对", "CRC 不符", "Flash 出错", "刷屏失败"]
MODULES = ["照片", "壁纸", "工牌", "清单"]
ST_RECEIVING, ST_REFRESHING, ST_DONE, ST_ERROR = 2, 3, 4, 5
SYNC_EVERY = 16         # 每发这么多包读一次状态, 等设备收齐再继续 (电脑端的流控)


def parse(b):
    state, err, received = struct.unpack("<BBI", bytes(b[:6]))
    return state, err, received


def bits(v, n):
    return [i for i in range(n) if v >> i & 1]


def describe(b):
    b = bytes(b)
    state, err, received = parse(b)
    text = f"状态 {STATES[state]}, 错误 {ERRORS[err]}, 已收 {received}"
    if len(b) >= 16:
        cur = "无" if b[6] == 0xFF else f"{MODULES[b[6]]} 第 {b[7]} 张"
        photo, wall = struct.unpack("<HH", b[8:12])
        text += (f"\n    屏上: {cur}"
                 f"\n    照片 {bits(photo, 10)}  壁纸 {bits(wall, 10)}  工牌 {'有' if b[12] else '无'}"
                 f"  清单底图 {'有' if b[13] else '无'}, {b[14]} 项, 已完成 {bits(b[15], 8)}")
    if len(b) >= 22 and b[20] != 0xFF:
        text += f"\n    正在刷成: {MODULES[b[20]]} 第 {b[21]} 张"
    if len(b) >= 20:
        text += f"\n    出厂内容所在的槽 {bits(struct.unpack('<I', b[16:20])[0], 22)}"
    if len(b) >= 26:
        text += f"\n    出厂内容的语言 {'中文' if b[25] & 2 else '英文'}"
    return text


async def main(a):
    img = b""
    if a.image:
        img = open(a.image, "rb").read()
        crc = zlib.crc32(img)
        print(f"图像 {len(img)} 字节, CRC32 {crc:08x}, {MODULES[a.module]} 第 {a.index} 张")

    print("扫描中...")
    dev = await BleakScanner.find_device_by_filter(
        lambda d, ad: SVC in [u.lower() for u in ad.service_uuids], timeout=15)
    if dev is None:
        sys.exit("没找到工卡 (15 秒内没有扫到)。如果手机 App 正连着它, 先关掉手机蓝牙或 App")
    print(f"找到 {dev.name} ({dev.address})")

    status = asyncio.Queue()
    async with BleakClient(dev) as c:
        await c.start_notify(CTRL, lambda _, b: status.put_nowait(bytes(b)))

        async def wait_for(targets, timeout):
            end = time.monotonic() + timeout
            while True:
                left = end - time.monotonic()
                if left <= 0:
                    sys.exit(f"等待状态 {[STATES[t] for t in targets]} 超时")
                try:
                    b = await asyncio.wait_for(status.get(), left)
                except asyncio.TimeoutError:
                    continue
                st = parse(b)
                print(f"  状态 {STATES[st[0]]}, 错误 {ERRORS[st[1]]}, 已收 {st[2]}")
                if st[0] == ST_ERROR:
                    sys.exit("设备报错: " + ERRORS[st[1]])
                if st[0] in targets:
                    return st

        async def cmd(data):
            try:
                await c.write_gatt_char(CTRL, bytes(data), response=True)
                return True
            except Exception as e:
                print(f"  命令被拒绝: {e}")
                return False

        print("  " + describe(await c.read_gatt_char(CTRL)))
        if a.info:
            print((await c.read_gatt_char(INFO)).decode("utf-8", "replace"))
        if a.todo:
            parts = [int(x, 0) for x in a.todo.split(",")]
            count, done, refresh = parts[0], parts[1], parts[2] if len(parts) > 2 else 0
            widths = [200 + 20 * i for i in range(8)]           # 测试用的删除线宽度
            if await cmd(struct.pack("<BBBB8H", 0x06, count, done, refresh, *widths)) and refresh:
                await wait_for([ST_DONE], 120)
        if a.lang:
            # 屏上正好是出厂的工牌或清单时会重刷一次, 否则很快就回到空闲
            if await cmd([0x09, 1 if a.lang == "zh" else 0]):
                await asyncio.sleep(1.5)
                if parse(await c.read_gatt_char(CTRL))[0] == ST_REFRESHING:
                    await wait_for([ST_DONE], 120)
        if a.delete:
            await cmd([0x05, a.module, a.index])
        if a.show:
            t0 = time.monotonic()
            if await cmd([0x04, a.module, a.index]):
                await wait_for([ST_DONE], 120)
                print(f"已显示, 用时 {time.monotonic() - t0:.1f} 秒")
        if img:
            chunk = c.services.get_characteristic(DATA).max_write_without_response_size
            t0 = time.monotonic()
            if not await cmd(struct.pack("<BIIBB", 0x01, len(img), crc, a.module, a.index)):
                return
            await wait_for([ST_RECEIVING], 15)
            t1 = time.monotonic()
            sent = 0
            n = 0
            while sent < len(img):
                await c.write_gatt_char(DATA, img[sent:sent + chunk], response=False)
                sent += min(chunk, len(img) - sent)
                n += 1
                if n % SYNC_EVERY == 0 or sent == len(img):
                    deadline = time.monotonic() + 5
                    while True:
                        state, err, received = parse(await c.read_gatt_char(CTRL))
                        if received == sent:
                            break
                        if state != ST_RECEIVING or time.monotonic() > deadline:
                            sys.exit(f"设备只收到 {received}/{sent} 字节, 状态 {STATES[state]}")
                        await asyncio.sleep(0.02)
            t2 = time.monotonic()
            print(f"每包 {chunk} 字节, 擦除 {t1 - t0:.1f} 秒, 发送 {t2 - t1:.1f} 秒 ({sent / (t2 - t1) / 1000:.1f} KB/s)")
            await cmd([0x02, 0 if a.no_show else 1])
            await wait_for([ST_DONE], 120)
            print(f"{'已存入' if a.no_show else '已显示'}, 用时 {time.monotonic() - t2:.1f} 秒")
        print("  " + describe(await c.read_gatt_char(CTRL)))


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description="通过 BLE 操作工卡")
    ap.add_argument("image", nargs="?")
    ap.add_argument("-m", "--module", type=int, default=0, choices=range(4))
    ap.add_argument("-i", "--index", type=int, default=0)
    ap.add_argument("--no-show", action="store_true", help="只存不显示")
    ap.add_argument("--show", action="store_true")
    ap.add_argument("--delete", action="store_true")
    ap.add_argument("--todo")
    ap.add_argument("--lang", choices=["en", "zh"], help="出厂内容的语言")
    ap.add_argument("--status", action="store_true")
    ap.add_argument("--info", action="store_true")
    a = ap.parse_args()
    if not (a.image or a.status or a.info or a.show or a.delete or a.todo or a.lang):
        sys.exit(__doc__)
    asyncio.run(main(a))

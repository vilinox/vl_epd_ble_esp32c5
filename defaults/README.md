# 出厂演示内容

工卡第一次开机时，会把这里配置的一套内容装进四个模块，并刷出开机画面。
这样不连手机，只用三个按键就能演示全部功能。

![总览](preview.png)

## 默认配置清单

配置在 [`manifest.json`](manifest.json)，目前是：

| 模块 | 默认内容 | 数量 | 演示方法 |
|---|---|---|---|
| 照片 | 海边日落、雪山、热气球 | 3 张（最多 10） | 按 K1 切过来，再按换下一张 |
| 壁纸 | 色块、日出、山峦、几何 | 4 张（最多 10） | 按 K2 切过来，再按换下一张 |
| 工牌 | Lu Xingzhou, YAOCHI EV, President & CEO；中文是陆行舟，曜驰电动总裁兼首席执行官（虚构） | 1 张，英文、中文各一份 | 开机画面；按 K3 切过来 |
| 每日清单 | CEO Schedule / 总裁日程，7 项，前 2 项已完成 | 1 份，英文、中文各一份 | 默认没有分到按键。在 App 的设备设置里把一个键改成清单后，按它切过来，再按勾掉下一项 |

上面是默认的按键分配（K1 照片、K2 壁纸、K3 工牌），可以在 App 的设备设置里改。

## 语言

照片和壁纸没有文字，不分语言。工牌和清单英文、中文各打包一份，工卡按自己的语言装其中一份：

- 工卡默认是英文。
- App 连上后会把工卡的语言设成和 App 一致：App 界面是中文就是中文，其他语言都是英文。
- 换语言时，仍是出厂内容的工牌、清单换成另一种语言的那一份；用户自己发的内容不动。

用电脑也能改：`python tools/send_image.py --lang zh`（或 `en`）。

## 什么时候装入

- **第一次开机**：NVS 里没有目录时自动装入，约 6 秒，然后刷屏约 30 秒。
- **长按 K3 5 秒**：恢复出厂演示内容。按住 1 秒时亮红灯提醒，这时松手就取消。
  恢复会清空工卡里现有的全部内容。

演示内容可以在 App 里删除或覆盖，和普通内容一样。工卡会在状态里告诉 App 哪些位置还是出厂内容，App 用内置的同一套图显示缩略图，并认出出厂壁纸是哪一张。

## 修改默认内容

1. 改 `manifest.json`。每一项的 `file` 是相对本目录的图片路径，`name`（英文名）和 `name_zh`（中文名）只是给人看的。
   - 带文字的项再写一个 `file_zh`，就会英文、中文各打包一帧；不写 `file_zh` 的不分语言。
   - `startup`：开机画面是哪个模块的第几张。
   - 照片可以换成任意图片，会居中裁成 2:3 再抖动成六色。可以给单张加
     `gamma`、`white_point`、`contrast`、`saturation`、`crop_x`、`crop_y`。
   - `todo` 里的 `count`、`done`、`widths`（英文底图）、`widths_zh`（中文底图）是清单的状态数据，
     要和底图一致，从 `frames/export.json` 里抄。
2. 生成 `defaults.bin`（需要 numpy 和 Pillow）：

   ```sh
   python3 tools/make_defaults.py
   ```

   它同时把每一帧的图写到 `ios/EinkBadge/Factory`，编进 App 用来做缩略图。所以 App 也要重新编译安装。
3. `idf.py flash` 会把它一起烧进 `defaults` 分区。
   已经用过的工卡要长按 K3 5 秒才会换成新内容。

## 目录里的文件

| 文件 | 来源 |
|---|---|
| `manifest.json` | 手写的配置清单 |
| `photos/*.jpg` | `tools/make_demo_photos.py` 用程序画的，没有版权和肖像问题 |
| `frames/*.png`、`frames/export.json` | iOS App 导出的壁纸、工牌、清单画面，和 App 里的示例是同一套代码画的。工牌和清单是 `badge_en` / `badge_zh`、`todo_en` / `todo_zh` 两份 |
| `defaults.bin` | `tools/make_defaults.py` 的产物，烧录用 |
| `preview.png` | 同上，总览图 |

### 重新导出 frames

改了 App 里的壁纸、工牌模板或示例内容后，在 `ios` 目录运行：

```sh
xcodebuild -project EinkBadge.xcodeproj -scheme EinkBadge \
  -destination 'platform=iOS Simulator,name=<模拟器名>' \
  test -only-testing:EinkBadgeUITests/ExportDefaultsTests
```

文件会写到模拟器里 App 的 `Documents/defaults`，拷到 `frames/` 即可：

```sh
find ~/Library/Developer/CoreSimulator/Devices -type d -path '*Documents/defaults'
```

出厂清单不带日期，因为日期是画进底图的，放久了就不对。

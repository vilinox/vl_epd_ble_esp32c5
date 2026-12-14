/* HINK-T037A02 (3.7" E6, 480x720, IST7601/JD7601) 六色刷新驱动 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/*
 * 显存顺序 (上板实测): 共 480 行, 每行 720 像素 (360 字节), 行沿屏的长边方向。
 * FPC 朝上看屏: 第 0 行在最右侧, 逐行向左; 行内像素从上到下。
 * 每字节 2 像素 (前一个像素在高 4 位), 色码 0 黑 1 白 2 黄 3 红 5 蓝 6 绿。
 */
#define EPD_LINES       480
#define EPD_LINE_PIXELS 720
#define EPD_LINE_BYTES  (EPD_LINE_PIXELS / 2)
#define EPD_FRAME_BYTES (EPD_LINE_BYTES * EPD_LINES)    /* 172800 */

/*
 * 画面整体旋转 180 度。工卡的佩戴方向和最初假定的相反 (FPC 朝下), 所以默认打开。
 * 只在往屏里写数据时倒着送, 存储的帧数据、协议和 App 都还是"FPC 朝上"的那套顺序, 不用重发内容。
 */
#define EPD_ROTATE_180  1

void epd_gpio_init(void);
/* 取第 line 行 (0..EPD_LINES-1) 的 EPD_LINE_BYTES 字节 */
typedef const uint8_t *(*epd_line_fn)(int line, void *ctx);

/* 显示一帧, 数据逐行向 fn 要。阻塞约 30 秒。结束后屏进入深度睡眠 */
bool epd_show(epd_line_fn fn, void *ctx);
/*
 * 没有局部刷新。2026-12-12 在本板上试过两组按同类芯片惯例猜的窗口命令 (0x91/0x90/0x92 和 0x83),
 * 只写分钟那一块的数据: 刷新耗时和整屏一样 (25.3 秒), 刷出来整屏是杂点。
 * 说明芯片不认这两组命令, 而且每次刷新都是按显存驱动整块屏, 显存在复位/睡眠后不保留上一帧。
 */
/* 显示一帧现成的数据 (EPD_FRAME_BYTES 字节) */
bool epd_show_frame(const uint8_t *data);
/* 板上 RGB LED */
void epd_led(bool r, bool g, bool b);

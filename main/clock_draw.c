/*
 * 时钟画面, 480x720 竖图:
 *   上半  小时, 两位, 黑色
 *   下半  分钟, 两位, 红色
 *   底部  日期 2026-12-12 (左), 一周七格 (右, 今天那格涂红)
 *
 * 数字用七段数码管的画法, 每一段是一个矩形, 所以固件里不用放字库。
 * 下面的坐标必须和 App 的 ClockFace 保持一致。
 */
#include <string.h>
#include "epd.h"
#include "clock_draw.h"

#define IMG_W       480
#define IMG_H       720

#define BIG_W       190         /* 大数字 */
#define BIG_H       270
#define BIG_T       38          /* 笔画粗细 */
#define BIG_X0      40
#define BIG_X1      250
#define HOUR_Y      44
#define MIN_Y       350

#define SMALL_W     20          /* 日期的小数字 */
#define SMALL_H     36
#define SMALL_T     5
#define SMALL_PITCH 27
#define DATE_X      32
#define DATE_Y      656

#define CELL        16          /* 星期格 */
#define CELL_GAP    4
#define CELL_RIGHT  (IMG_W - 32)
#define CELL_Y      666
#define CELL_BORDER 2

#define C_BLACK 0x0
#define C_WHITE 0x1
#define C_RED   0x3

#define GLYPH_DASH  10

/* 七段: 位 0 a(上) 1 b(右上) 2 c(右下) 3 d(下) 4 e(左下) 5 f(左上) 6 g(中) */
static const uint8_t s_seg[11] = {
    0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F, 0x40,
};

static uint8_t s_line[EPD_LINE_BYTES];

/* 屏的一行 = 图像的一列, 行内第 y 个像素 = 图像的第 y 行 */
static void vfill(int y0, int h, uint8_t color)
{
    for (int y = y0 < 0 ? 0 : y0; y < y0 + h && y < IMG_H; y++) {
        uint8_t *b = &s_line[y >> 1];
        *b = (y & 1) ? ((*b & 0xF0) | color) : ((*b & 0x0F) | (color << 4));
    }
}

/* 在第 x 列上画一个七段数字落在这一列的部分。数字框左上角 (x0, y0), 宽 w 高 h, 笔画粗 t */
static void draw_digit(int x, int glyph, int x0, int y0, int w, int h, int t, uint8_t color)
{
    if (x < x0 || x >= x0 + w) {
        return;
    }
    uint8_t seg = s_seg[glyph];
    int half = (h - t) / 2;                     /* 上半截竖段的底 = 中间横段的顶 */
    bool left = x < x0 + t, right = x >= x0 + w - t;

    if (seg & 0x01) vfill(y0, t, color);                        /* a */
    if (seg & 0x40) vfill(y0 + half, t, color);                 /* g */
    if (seg & 0x08) vfill(y0 + h - t, t, color);                /* d */
    if ((seg & 0x20) && left)  vfill(y0, half + t, color);      /* f */
    if ((seg & 0x10) && left)  vfill(y0 + half, h - half, color);   /* e */
    if ((seg & 0x02) && right) vfill(y0, half + t, color);      /* b */
    if ((seg & 0x04) && right) vfill(y0 + half, h - half, color);   /* c */
}

const uint8_t *clock_line(int line, void *ctx)
{
    const clock_view_t *v = ctx;
    int x = IMG_W - 1 - line;                   /* 第 0 行是图像最右一列 */

    memset(s_line, (C_WHITE << 4) | C_WHITE, sizeof(s_line));

    int h1 = v->valid ? v->hour / 10 : GLYPH_DASH, h2 = v->valid ? v->hour % 10 : GLYPH_DASH;
    int m1 = v->valid ? v->min / 10 : GLYPH_DASH,  m2 = v->valid ? v->min % 10 : GLYPH_DASH;
    draw_digit(x, h1, BIG_X0, HOUR_Y, BIG_W, BIG_H, BIG_T, C_BLACK);
    draw_digit(x, h2, BIG_X1, HOUR_Y, BIG_W, BIG_H, BIG_T, C_BLACK);
    draw_digit(x, m1, BIG_X0, MIN_Y, BIG_W, BIG_H, BIG_T, C_RED);
    draw_digit(x, m2, BIG_X1, MIN_Y, BIG_W, BIG_H, BIG_T, C_RED);

    if (!v->valid) {
        return s_line;
    }

    /* 日期: YYYY-MM-DD */
    const uint8_t date[10] = {
        v->year / 1000 % 10, v->year / 100 % 10, v->year / 10 % 10, v->year % 10, GLYPH_DASH,
        v->mon / 10, v->mon % 10, GLYPH_DASH, v->day / 10, v->day % 10,
    };
    for (int i = 0; i < 10; i++) {
        draw_digit(x, date[i], DATE_X + i * SMALL_PITCH, DATE_Y, SMALL_W, SMALL_H, SMALL_T, C_BLACK);
    }

    /* 一周七格, 右对齐; 今天那格涂红 */
    int first = CELL_RIGHT - 7 * CELL - 6 * CELL_GAP;
    if (x >= first && x < CELL_RIGHT) {
        int rel = x - first, i = rel / (CELL + CELL_GAP), cx = rel % (CELL + CELL_GAP);
        if (cx < CELL) {
            vfill(CELL_Y, CELL, C_BLACK);
            if (cx >= CELL_BORDER && cx < CELL - CELL_BORDER) {
                vfill(CELL_Y + CELL_BORDER, CELL - 2 * CELL_BORDER, i == v->wday ? C_RED : C_WHITE);
            }
        }
    }
    return s_line;
}

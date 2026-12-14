/*
 * 每日清单的画面 = 手机画好的底图 + 固件按状态数据叠加的部分。
 *
 * 底图 (一帧, 存在清单槽里): 标题、日期、每一项的文字、空的勾选框、底部的横线和"已完成"三个字。
 * 固件叠加: 已完成项的绿色勾选框和删除线, 底部的 "2/7" 数字和进度格。
 * 这样在工卡上按键勾掉一项时不需要手机, 固件里也不用放中文字库。
 *
 * 下面的坐标是 480x720 竖图里的位置, 必须和 App 的 TodoTemplate 保持一致。
 */
#include <string.h>
#include "epd.h"
#include "todo_draw.h"

#define IMG_W           480
#define IMG_H           720
#define ROW_Y0          138         /* 第一项的顶边 */
#define ROW_H           64
#define BOX_X           32          /* 勾选框 */
#define BOX_DY          14
#define BOX_SIZE        36
#define TEXT_X          86          /* 文字左边, 删除线从这里开始 */
#define TEXT_MAX_W      (IMG_W - TEXT_X - 28)
#define STRIKE_DY       32
#define STRIKE_H        3
#define CELL            22          /* 底部进度格 */
#define CELL_GAP        6
#define CELL_RIGHT      (IMG_W - 32)
#define CELL_Y          (IMG_H - 53)
#define CELL_BORDER     3
#define DIGIT_X         124         /* "2/7" 的左边, 跟在底图的"已完成"后面 */
#define DIGIT_Y         (IMG_H - 53)
#define DIGIT_SCALE     3           /* 5x7 点阵放大 3 倍 */

#define C_BLACK 0x0
#define C_WHITE 0x1
#define C_GREEN 0x6

/* 36x36 的对勾, 第 y 行第 x 位为 1 表示白色 */
static const uint64_t s_check[BOX_SIZE] = {
    0x000000000ULL, 0x000000000ULL, 0x000000000ULL, 0x000000000ULL,
    0x000000000ULL, 0x000000000ULL, 0x000000000ULL, 0x000000000ULL,
    0x010000000ULL, 0x078000000ULL, 0x1fc000000ULL, 0x0fc000000ULL,
    0x07e000000ULL, 0x03f000000ULL, 0x03f800000ULL, 0x01fc00000ULL,
    0x00fe00000ULL, 0x007e00000ULL, 0x003f00100ULL, 0x001f80380ULL,
    0x001fc07c0ULL, 0x000fe0f80ULL, 0x0007f1f00ULL, 0x0003f3e00ULL,
    0x0001ffc00ULL, 0x0000ff800ULL, 0x0000ff000ULL, 0x00007e000ULL,
    0x000024000ULL, 0x000000000ULL, 0x000000000ULL, 0x000000000ULL,
    0x000000000ULL, 0x000000000ULL, 0x000000000ULL, 0x000000000ULL
};

/* 5x7 点阵: 0-9 和 '/'。每行 5 位, 最高位在左 */
static const uint8_t s_font[11][7] = {
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
    {0x01, 0x01, 0x02, 0x04, 0x08, 0x10, 0x10},
};

static uint8_t s_line[EPD_LINE_BYTES];

/* 屏的一行 = 图像的一列, 行内第 y 个像素 = 图像的第 y 行。每字节 2 像素, 前一个在高 4 位 */
static inline void put(int y, uint8_t color)
{
    if (y < 0 || y >= IMG_H) {
        return;
    }
    uint8_t *b = &s_line[y >> 1];
    *b = (y & 1) ? ((*b & 0xF0) | color) : ((*b & 0x0F) | (color << 4));
}

static void vfill(int y0, int h, uint8_t color)
{
    for (int y = y0; y < y0 + h; y++) {
        put(y, color);
    }
}

static int popcount8(uint8_t v)
{
    int n = 0;
    for (; v; v &= v - 1) {
        n++;
    }
    return n;
}

/* 在第 x 列上画字符串 "d/n" 落在这一列的部分 */
static void draw_digits(int x, int done, int count)
{
    const int glyphs[3] = { done, 10, count };
    int rel = x - DIGIT_X;
    int step = 6 * DIGIT_SCALE;                 /* 每个字符 5 列加 1 列间隔 */

    if (rel < 0 || rel >= 3 * step) {
        return;
    }
    int col = (rel % step) / DIGIT_SCALE;
    if (col >= 5) {
        return;
    }
    const uint8_t *g = s_font[glyphs[rel / step]];
    for (int row = 0; row < 7; row++) {
        if (g[row] & (0x10 >> col)) {
            vfill(DIGIT_Y + row * DIGIT_SCALE, DIGIT_SCALE, C_BLACK);
        }
    }
}

const uint8_t *todo_line(int line, void *ctx)
{
    const todo_view_t *v = ctx;
    int x = IMG_W - 1 - line;                   /* 第 0 行是图像最右一列 */
    int count = v->meta.count > TODO_MAX_ITEMS ? TODO_MAX_ITEMS : v->meta.count;
    uint8_t done = v->meta.done & (uint8_t)((1u << count) - 1);
    int ndone = popcount8(done);

    memcpy(s_line, v->base + line * EPD_LINE_BYTES, EPD_LINE_BYTES);

    for (int i = 0; i < count; i++) {
        if (!(done & (1 << i))) {
            continue;
        }
        int row_y = ROW_Y0 + i * ROW_H;
        if (x >= BOX_X && x < BOX_X + BOX_SIZE) {               /* 绿底白勾 */
            for (int yy = 0; yy < BOX_SIZE; yy++) {
                put(row_y + BOX_DY + yy, (s_check[yy] >> (x - BOX_X)) & 1 ? C_WHITE : C_GREEN);
            }
        }
        int w = v->meta.width[i] > TEXT_MAX_W ? TEXT_MAX_W : v->meta.width[i];
        if (x >= TEXT_X && x < TEXT_X + w) {                    /* 删除线 */
            vfill(row_y + STRIKE_DY, STRIKE_H, C_BLACK);
        }
    }

    if (count > 0) {
        draw_digits(x, ndone, count);
        int left = CELL_RIGHT - count * CELL - (count - 1) * CELL_GAP;
        int rel = x - left;
        if (rel >= 0 && rel < count * (CELL + CELL_GAP) - CELL_GAP && rel % (CELL + CELL_GAP) < CELL) {
            int i = rel / (CELL + CELL_GAP), cx = rel % (CELL + CELL_GAP);
            vfill(CELL_Y, CELL, C_BLACK);
            if (cx >= CELL_BORDER && cx < CELL - CELL_BORDER) {
                vfill(CELL_Y + CELL_BORDER, CELL - 2 * CELL_BORDER, i < ndone ? C_GREEN : C_WHITE);
            }
        }
    }
    return s_line;
}

/* 时钟画面: 固件自己画, 不存图。见 clock_draw.c */
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool    valid;      /* 时间还没对过时画横线 */
    uint8_t hour, min;
    uint16_t year;
    uint8_t mon, day;
    uint8_t wday;       /* 0 = 周一 ... 6 = 周日 */
} clock_view_t;

/* 给 epd_show 用的取行函数, ctx 是 clock_view_t* */
const uint8_t *clock_line(int line, void *ctx);

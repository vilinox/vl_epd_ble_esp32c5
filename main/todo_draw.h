/* 每日清单: 底图上叠加勾选状态。见 todo_draw.c */
#pragma once
#include <stdint.h>

#define TODO_MAX_ITEMS 8

typedef struct {
    uint8_t  count;                     /* 清单有几项 */
    uint8_t  done;                      /* 位图: 第 i 位为 1 表示第 i 项已完成 */
    uint16_t width[TODO_MAX_ITEMS];     /* 每一项文字的像素宽度, 画删除线用 */
} todo_meta_t;

typedef struct {
    const uint8_t *base;                /* 底图, 一帧 */
    todo_meta_t meta;
} todo_view_t;

/* 给 epd_show 用的取行函数, ctx 是 todo_view_t* */
const uint8_t *todo_line(int line, void *ctx);

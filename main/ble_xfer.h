/*
 * BLE 收图服务 (协议见 ../PROTOCOL.md)
 *   Service 8E1A0001-6B2D-4C3F-9A57-3D4E5F607182
 *   CTRL    8E1A0002-...  write / read / notify   命令与状态
 *   DATA    8E1A0003-...  write without response  图像原始字节
 *   INFO    8E1A0004-...  read                    设备信息, "键=值" 文本
 */
#pragma once
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#define XFER_STATUS_LEN 26      /* 见 PROTOCOL.md 的"状态" */

/* CTRL 写入被拒绝时返回的 ATT 应用错误码 */
#define XFER_ATT_BUSY       0x80    /* 正在擦除或刷新 */
#define XFER_ATT_BAD_CMD    0x81    /* 命令或长度不认识 */
#define XFER_ATT_BAD_STATE  0x82    /* 当前状态下不能执行 */
#define XFER_ATT_EMPTY      0x83    /* 要显示或删除的位置没有内容 */

/* device_info.c */
void   device_info_init(void);
size_t device_info_text(char *out, size_t size);

void ble_xfer_init(void);
bool ble_xfer_connected(void);
void ble_xfer_notify_status(void);

/* 以下由 main.c 实现, 在 NimBLE host 任务里被调用 */
int  xfer_on_ctrl(const uint8_t *buf, size_t len);     /* 返回 0 或 XFER_ATT_x */
void xfer_on_data(const uint8_t *buf, size_t len);
void xfer_get_status(uint8_t out[XFER_STATUS_LEN]);
void xfer_on_disconnect(void);

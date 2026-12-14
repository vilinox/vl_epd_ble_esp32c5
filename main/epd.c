/*
 * 时序与厂驱 3D7_E6_480x720_7601.c 一致, 已在本板验证 (同 esp32c5_epd_photo):
 *   RESET x2 -> 等 BUSY 高 -> E9 01 -> 10 + 一帧数据 -> 04 -> 12 00 -> 02 00 -> 07 A5
 */
#include <string.h>
#include "epd.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_rom_sys.h"
#include "esp_log.h"

static const char *TAG = "EPD";

/* 引脚: 原理图 esp32-c5-lcd_3r7_v1p0 */
#define PIN_BUSY    GPIO_NUM_3      /* 低 = 忙 */
#define PIN_RST     GPIO_NUM_0
#define PIN_DC      GPIO_NUM_7
#define PIN_CS      GPIO_NUM_8
#define PIN_SCL     GPIO_NUM_9
#define PIN_SDA     GPIO_NUM_10
#define PIN_LED_R   GPIO_NUM_26     /* RGB LED 共阳, 低电平亮 */
#define PIN_LED_G   GPIO_NUM_25
#define PIN_LED_B   GPIO_NUM_23

void epd_led(bool r, bool g, bool b)
{
    gpio_set_level(PIN_LED_R, !r);
    gpio_set_level(PIN_LED_G, !g);
    gpio_set_level(PIN_LED_B, !b);
}

static void spi_write_byte(uint8_t v)
{
    for (int i = 0; i < 8; i++) {
        gpio_set_level(PIN_SDA, (v & 0x80) ? 1 : 0);
        esp_rom_delay_us(1);
        gpio_set_level(PIN_SCL, 1);
        esp_rom_delay_us(1);
        gpio_set_level(PIN_SCL, 0);
        v <<= 1;
    }
}

static void epd_write(uint8_t v, int dc)
{
    gpio_set_level(PIN_CS, 1);
    gpio_set_level(PIN_CS, 0);
    gpio_set_level(PIN_SCL, 0);
    gpio_set_level(PIN_DC, dc);
    spi_write_byte(v);
    gpio_set_level(PIN_CS, 1);
}

static void epd_cmd(uint8_t cmd)   { epd_write(cmd, 0); }
static void epd_data(uint8_t data) { epd_write(data, 1); }

/* 等 BUSY 变高(空闲)。返回等待毫秒数, 超时返回 -1 */
static int epd_wait_busy(const char *what, int timeout_ms)
{
    int t = 0;

    while (gpio_get_level(PIN_BUSY) == 0) {
        vTaskDelay(pdMS_TO_TICKS(10));
        t += 10;
        if (t >= timeout_ms) {
            ESP_LOGE(TAG, "%s: BUSY 一直为低, 超时 %d ms", what, timeout_ms);
            return -1;
        }
    }
    ESP_LOGI(TAG, "%s: BUSY 释放, 用时 %d ms", what, t);
    return t;
}

void epd_gpio_init(void)
{
    const gpio_num_t outs[] = {PIN_RST, PIN_DC, PIN_CS, PIN_SCL, PIN_SDA,
                               PIN_LED_R, PIN_LED_G, PIN_LED_B};

    for (size_t i = 0; i < sizeof(outs) / sizeof(outs[0]); i++) {
        gpio_reset_pin(outs[i]);
        gpio_set_direction(outs[i], GPIO_MODE_OUTPUT);
    }
    gpio_reset_pin(PIN_BUSY);
    gpio_set_direction(PIN_BUSY, GPIO_MODE_INPUT);
    gpio_set_pull_mode(PIN_BUSY, GPIO_FLOATING);

    gpio_set_level(PIN_CS, 1);
    gpio_set_level(PIN_SCL, 0);
    gpio_set_level(PIN_SDA, 1);
    gpio_set_level(PIN_DC, 1);
    gpio_set_level(PIN_RST, 1);
    epd_led(false, false, false);
}

static int epd_reset(void)
{
    for (int i = 0; i < 2; i++) {
        gpio_set_level(PIN_RST, 0);
        vTaskDelay(pdMS_TO_TICKS(20));
        gpio_set_level(PIN_RST, 1);
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    int r = epd_wait_busy("reset", 5000);
    vTaskDelay(pdMS_TO_TICKS(10));
    return r;
}

static const uint8_t *frame_line(int line, void *ctx)
{
    return (const uint8_t *)ctx + line * EPD_LINE_BYTES;
}

bool epd_show_frame(const uint8_t *data)
{
    return epd_show(frame_line, (void *)data);
}

/* 取显存里的第 line 行 (已经考虑 180 度旋转), 写到 out */
static void ram_row(int line, epd_line_fn fn, void *ctx, uint8_t *out)
{
#if EPD_ROTATE_180
    /* 旋转 180 度: 行倒着取, 行内像素也倒过来 (字节逆序, 每字节里的两个像素对调) */
    const uint8_t *row = fn(EPD_LINES - 1 - line, ctx);
    for (int i = 0; i < EPD_LINE_BYTES; i++) {
        uint8_t b = row[EPD_LINE_BYTES - 1 - i];
        out[i] = (uint8_t)((b << 4) | (b >> 4));
    }
#else
    memcpy(out, fn(line, ctx), EPD_LINE_BYTES);
#endif
}

/* 上电、刷新、断电、睡眠。数据已经写进屏里之后调用 */
static bool epd_refresh(void)
{
    bool ok = true;

    epd_cmd(0x04);                      /* 上电 */
    vTaskDelay(pdMS_TO_TICKS(10));
    if (epd_wait_busy("power on", 10000) < 0) {
        ok = false;
    }

    ESP_LOGI(TAG, "刷新中, 约 25 秒, 屏会闪烁...");
    epd_cmd(0x12);
    epd_data(0x00);
    vTaskDelay(pdMS_TO_TICKS(10));
    int t = epd_wait_busy("refresh", 90000);
    if (t < 1000) {
        ok = false;                     /* 超时, 或太短说明没真正刷新 */
    }

    epd_cmd(0x02);                      /* 无论成败都必须断高压 */
    epd_data(0x00);
    vTaskDelay(pdMS_TO_TICKS(10));
    epd_wait_busy("power off", 10000);
    vTaskDelay(pdMS_TO_TICKS(20));
    return ok;
}

bool epd_show(epd_line_fn fn, void *ctx)
{
    static uint8_t row[EPD_LINE_BYTES];

    if (epd_reset() < 0) {
        return false;
    }
    epd_cmd(0xE9);
    epd_data(0x01);

    ESP_LOGI(TAG, "写入一帧数据...");
    epd_cmd(0x10);
    for (int line = 0; line < EPD_LINES; line++) {
        ram_row(line, fn, ctx, row);
        for (int i = 0; i < EPD_LINE_BYTES; i++) {
            epd_data(row[i]);
        }
        if ((line & 0x0F) == 0) {
            vTaskDelay(1);              /* 让出 CPU */
        }
    }

    bool ok = epd_refresh();
    epd_cmd(0x07);                      /* 深度睡眠, 画面断电保持 */
    epd_data(0xA5);
    return ok;
}
